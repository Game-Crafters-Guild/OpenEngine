#include <gtest/gtest.h>

#include "EngineLogCapture.h"
#include "HangGuard.h"
#include "AssetCore/GUID.h"
#include "CBTTerrain/CBTPlanetShading.h"
#include "Components/SceneEntityTag.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "PageStreaming/Height/HeightmapMipChain.h"
#include "PageStreaming/PageResidency.h"
#include "PageStreaming/PageStore/PageStoreAccess.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "PageStreaming/PageStore/PageStorePatcher.h"
#include "PageStreaming/PageStore/PageStoreReader.h"
#include "PageStreaming/PageStore/PageStoreWriter.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceBakeInputs.h"
#include "TerrainECS/TerrainSurface/TerrainSurfacePageBaker.h"
#include "TerrainECS/TerrainSurface/TerrainSurfacePageDriver.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceRuleEval.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceStore.h"
#include "TerrainECS/TerrainHeightFunction/ITerrainHeightFunction.h"
#include "TerrainECS/TerrainHeightFunction/RevocableTerrainHeightFunction.h"
#include "TerrainECS/HeightPageStoreLoader.h"
#include "TerrainECS/TerrainHeightPageDriver.h"
#include "TerrainECS/Planet/PlanetPageRequester.h" // PlanetFaceSamples
#include "TerrainECS/Planet/PlanetSculptDab.h"
#include "TerrainECS/TerrainColorMap/TerrainColorMapBaker.h"
#include "TerrainECS/TerrainDefaultSurfaceRules.h"
#include "TerrainECS/TerrainEntityProvisioning.h"
#include "Types/ByteBuffer.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/TerrainAtlas.h" // BuildCoarseHeightField (the atlas coarse field)
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainSurface/TerrainSurfacePages.h"
#include "TerrainECS/TerrainHeightSource.h"
#include "TerrainECS/TerrainRenderedViews.h"
#include "TerrainECS/TerrainReprovisionDebounce.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainSplatComposite.h" // CompositeSplatTexel (zero-base rationale)
#include "TerrainECS/TileStreamingManager.h"
#include "CameraTeleportWindow.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "PageResidency/UploadedPages.h"
#include "TerrainModifierSystemTestAccess.h"
#include "TerrainRowBands.h" // TerrainECS/Source: RunRowBands, kBakeBandRows
#include "TerrainSurface/TerrainSurfaceBakeQueue.h" // TerrainECS/Source
#include "TerrainSurface/TerrainSurfaceSessionStore.h" // TerrainECS/Source: the session folders
#include "TerrainTestHelpers.h"
#include "TestTempDir.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;

struct ScopedTerrainService
{
    ScopedTerrainService()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
    }
    ~ScopedTerrainService()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
    }
};

constexpr float32 kWorldSize = 256.0f;
constexpr float32 kHeightScale = 64.0f;
constexpr uint32 kHeightmapDim = 129;

Terrain::TerrainConfig MakeTestConfig(uint32 dim = kHeightmapDim)
{
    Terrain::TerrainConfig cfg{};
    cfg.HeightmapWidth = dim;
    cfg.HeightmapHeight = dim;
    cfg.WorldSizeX = kWorldSize;
    cfg.WorldSizeZ = kWorldSize;
    cfg.HeightScale = kHeightScale;
    cfg.LODLevels = 4;
    return cfg;
}

// Mimic TerrainExtractionSystem's terrain-creation path: base fill, quadtree,
// procedural splatmap (which caches the splat bake height range).
TerrainHandle CreateBakedTerrainWithBase(TerrainService& svc,
                                         Components::TerrainBaseSource baseSource,
                                         const GUID& heightmapGuid,
                                         uint32 dim = kHeightmapDim)
{
    const TerrainHandle handle = svc.CreateTerrain(MakeTestConfig(dim));
    auto* data = svc.GetTerrainData(handle);
    std::shared_ptr<const Terrain::HeightfieldData> heightmap;
    if (baseSource == Components::TerrainBaseSource::HeightmapAsset && !heightmapGuid.IsNull())
        heightmap = svc.ResolveHeightmapAsset(heightmapGuid);
    FillHeightfieldBaseRegion(data->Heightfield, baseSource, heightmap.get(),
                              0, 0,
                              static_cast<int32>(dim) - 1,
                              static_cast<int32>(dim) - 1);
    data->MarkFullDirty();
    svc.RebuildQuadtree(handle);
    data->ResetSplatmapAndCommitRange();
    return handle;
}

TerrainHandle CreateBakedTerrain(TerrainService& svc)
{
    return CreateBakedTerrainWithBase(svc, Components::TerrainBaseSource::Flat, GUID{});
}

// Mirror the engine bootstrap: the primary world subscribes lifecycle events
// for the five modifier types (TerrainModifierSystem's change gating consumes
// Added/Removed — a destroyed modifier is invisible to Changed<> scans).
// Tests stand in for the engine tick's once-per-frame swap by calling
// world.SwapLifecycleEvents() after structural changes.
void RegisterModifierLifecycleEvents(ECS::World& world)
{
    // Folds the canonical root/effect lists rather than restating them, so a
    // component added to the gather cannot go silently unwatched here.
    TerrainECS::EnableTerrainModifierLifecycleEvents(world);
}

ECS::EntityHandle CreateTerrainEntity(
    ECS::World& world, TerrainHandle handle,
    Components::TerrainBaseSource baseSource = Components::TerrainBaseSource::Flat,
    const GUID& heightmapGuid = GUID{})
{
    auto e = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = kWorldSize;
    terrain.SizeZ = kWorldSize;
    terrain.HeightScale = kHeightScale;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;
    terrain.BaseSource = baseSource;
    if (!heightmapGuid.IsNull())
        terrain.TerrainAssetGuid.Set(heightmapGuid);
    world.AddComponentImmediate<Components::Terrain>(e, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(e, Components::WorldTransform{});
    return e;
}

// A circle volume carrying one flatten to an absolute world height.
ECS::EntityHandle CreateFlattenModifier(ECS::World& world, float32 x, float32 z, float32 targetHeight,
                                        float32 radius = 25.0f)
{
    auto e = world.CreateEntity();
    Components::TerrainModifierVolume vol{};
    vol.Shape = Components::TerrainVolumeShape::Circle;
    vol.Radius = radius;
    vol.Falloff = 8.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(e, vol);

    Components::TerrainFlattenEffect fx{};
    fx.UseVolumeHeight = false;
    fx.TargetHeight = targetHeight;
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(e, fx);

    Components::WorldTransform xf{};
    xf.Position.X = x;
    xf.Position.Z = z;
    world.AddComponentImmediate<Components::WorldTransform>(e, xf);
    return e;
}

// Add a rule that paints `materialSlot` where the one condition reads in [min, max].
void AddBandRule(Components::TerrainSurfaceRulesEffect& rules, uint32 materialSlot,
                 Components::TerrainRuleConditionKind kind, float32 min, float32 max, float32 feather)
{
    auto& rule = rules.Rules[rules.RuleCount++];
    rule.MaterialSlot = materialSlot;
    rule.Strength = 1.0f;
    rule.ConditionCount = 1;
    rule.Conditions[0].Kind = kind;
    rule.Conditions[0].Min = min;
    rule.Conditions[0].Max = max;
    rule.Conditions[0].Feather = feather;
}

// A Shape::Global volume carrying a Surface Rules effect.
ECS::EntityHandle CreateGlobalRulesVolume(ECS::World& world, const Components::TerrainSurfaceRulesEffect& rules)
{
    auto e = world.CreateEntity();

    Components::TerrainModifierVolume vol{};
    vol.Shape = Components::TerrainVolumeShape::Global;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(e, vol);
    world.AddComponentImmediate<Components::TerrainSurfaceRulesEffect>(e, rules);
    world.AddComponentImmediate<Components::WorldTransform>(e, Components::WorldTransform{});
    return e;
}

// A Shape::Global volume carrying one Surface Rules effect — the shape the
// Inspector's rules authoring takes, and the one whose dirty rect is every
// resident tile, which is what makes dragging one of its bands the expensive
// edit the preview cadence exists for.
ECS::EntityHandle CreateGlobalRulesModifier(ECS::World& world)
{
    Components::TerrainSurfaceRulesEffect rules{};
    AddBandRule(rules, /*materialSlot*/ 1, Components::TerrainRuleConditionKind::HeightMeters,
                0.2f * kHeightScale, 0.8f * kHeightScale, 0.05f * kHeightScale);
    return CreateGlobalRulesVolume(world, rules);
}

// Texels carrying any material weight. The unbaked base is all zero, so every splat
// comparison needs this as a POSITIVE CONTROL: two all-zero splatmaps are byte-equal
// for the trivial reason, and a seam test that lost its rules would pass while
// measuring nothing.
std::size_t WeightedTexelCount(const std::vector<uint8>& splatmap)
{
    std::size_t count = 0;
    for (std::size_t i = 0; i + 3 < splatmap.size(); i += 4)
        if (splatmap[i] | splatmap[i + 1] | splatmap[i + 2] | splatmap[i + 3])
            ++count;
    return count;
}

// A spherical (planet) terrain entity. The heightfield handle is unused on the sphere
// path (relief is procedural), but a live handle keeps it consistent with the render
// resolver's liveness.
ECS::EntityHandle CreatePlanetEntity(ECS::World& world, TerrainHandle handle)
{
    auto e = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = 2000.0f;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;
    world.AddComponentImmediate<Components::Terrain>(e, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(e, Components::WorldTransform{});
    return e;
}

using TerrainTests::PlanetLayerHeight;

// A noise effect — one of the sphere-supported effect kinds (with stamp, flatten
// and SculptZone).
ECS::EntityHandle CreateNoiseModifier(ECS::World& world, float32 x, float32 z)
{
    auto e = world.CreateEntity();
    Components::TerrainModifierVolume vol{};
    vol.Shape = Components::TerrainVolumeShape::Circle;
    vol.Radius = 25.0f;
    vol.Falloff = 8.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(e, vol);

    Components::TerrainNoiseEffect fx{};
    fx.Amplitude = 5.0f;
    fx.FeatureSize = 32.0f;
    fx.Octaves = 3u;
    world.AddComponentImmediate<Components::TerrainNoiseEffect>(e, fx);

    Components::WorldTransform xf{};
    xf.Position.X = x;
    xf.Position.Z = z;
    world.AddComponentImmediate<Components::WorldTransform>(e, xf);
    return e;
}

ECS::EntityHandle CreateStampModifier(ECS::World& world, float32 x, float32 z,
                                      const GUID& maskGuid)
{
    auto e = world.CreateEntity();
    Components::TerrainModifierVolume vol{};
    vol.Shape = Components::TerrainVolumeShape::Circle;
    vol.Radius = 25.0f;
    vol.Falloff = 8.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(e, vol);

    Components::TerrainStampEffect fx{};
    fx.HeightScale = 20.0f;
    fx.Rotation = 30.0f;
    fx.Blend = Components::TerrainModifierBlend::Add;
    if (!maskGuid.IsNull())
        fx.StampAssetGuid.Set(maskGuid);
    world.AddComponentImmediate<Components::TerrainStampEffect>(e, fx);

    Components::WorldTransform xf{};
    xf.Position.X = x;
    xf.Position.Z = z;
    world.AddComponentImmediate<Components::WorldTransform>(e, xf);
    return e;
}

// Asymmetric procedural mask so rotation/orientation mistakes change the bake.
std::vector<float32> MakeGradientMask(uint32 width, uint32 height)
{
    std::vector<float32> texels(static_cast<size_t>(width) * height);
    for (uint32 z = 0; z < height; ++z)
        for (uint32 x = 0; x < width; ++x)
        {
            const float32 u = static_cast<float32>(x) / static_cast<float32>(width - 1);
            const float32 v = static_cast<float32>(z) / static_cast<float32>(height - 1);
            texels[static_cast<size_t>(z) * width + x] = 0.15f + 0.7f * u * (0.3f + 0.7f * v);
        }
    return texels;
}

// Extraction's consumption is a cursor advance now (nobody clears shared
// state) — returns the cursor value the consumer would hold afterwards.
uint64 SimulateExtractionConsumed(TerrainData& data)
{
    data.SplatmapDirty = false;
    return data.HeightfieldVersion;
}

// ---- Sphere (planet) modifier helpers -------------------------------------------------------
// These tests' planets stand at the world origin, so a modifier's world position is its direction from the
// planet's center and its distance from it. These helpers place a modifier at a full 3D world point.
struct Dir3 { float32 x, y, z; };

Dir3 Normalize3(Dir3 d)
{
    const float32 len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    const float32 inv = len > 0.0f ? 1.0f / len : 0.0f;
    return {d.x * inv, d.y * inv, d.z * inv};
}

ECS::EntityHandle CreateSphereFlattenModifier(ECS::World& world, Dir3 worldPos, float32 radius,
                                              float32 falloff, bool useEntityHeight,
                                              float32 targetHeight)
{
    auto e = world.CreateEntity();
    Components::TerrainModifierVolume vol{};
    vol.Shape = Components::TerrainVolumeShape::Circle;
    vol.Radius = radius;
    vol.Falloff = falloff;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(e, vol);

    Components::TerrainFlattenEffect fx{};
    fx.UseVolumeHeight = useEntityHeight;
    fx.TargetHeight = targetHeight;
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(e, fx);

    Components::WorldTransform xf{};
    xf.Position.X = worldPos.x;
    xf.Position.Y = worldPos.y;
    xf.Position.Z = worldPos.z;
    world.AddComponentImmediate<Components::WorldTransform>(e, xf);
    return e;
}

ECS::EntityHandle CreateSphereStampModifier(ECS::World& world, Dir3 worldPos, float32 radius,
                                            float32 falloff, float32 heightScale,
                                            Components::TerrainModifierBlend blend)
{
    auto e = world.CreateEntity();
    Components::TerrainModifierVolume vol{};
    vol.Shape = Components::TerrainVolumeShape::Circle;
    vol.Radius = radius;
    vol.Falloff = falloff;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(e, vol);

    Components::TerrainStampEffect fx{};
    fx.HeightScale = heightScale;
    fx.Blend = blend;
    // No StampAssetGuid → the documented flat-white mask (a uniform disc), so the test needs no
    // texture asset / AssetManager.
    world.AddComponentImmediate<Components::TerrainStampEffect>(e, fx);

    Components::WorldTransform xf{};
    xf.Position.X = worldPos.x;
    xf.Position.Y = worldPos.y;
    xf.Position.Z = worldPos.z;
    world.AddComponentImmediate<Components::WorldTransform>(e, xf);
    return e;
}
} // namespace

// The load-bearing parity test: after a modifier edit, the region re-bake must
// produce heightfield samples and splatmap bytes IDENTICAL to a fresh full
// bake of the final modifier state. Bit-equality against the full bake proves
// both halves at once: in-region samples equal the full bake, and out-region
// samples were left exactly as a full bake would have produced them.
TEST(TerrainRegionBake, RegionBakeMatchesFullBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    // Terrain A: initial modifier bake, then a modifier move → region re-bake
    // covering where the modifier was AND where it is.
    const TerrainHandle handleA = CreateBakedTerrain(svc);
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTerrainEntity(worldA, handleA);
    auto modA = CreateFlattenModifier(worldA, 30.0f, 40.0f, 20.0f);

    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f); // initial bake (full: no baseline yet)
    DirtyRegionLog::Region hfRegion;
    ASSERT_TRUE(dataA->HeightfieldDirtyLog.CollectSince(0, hfRegion));
    const uint64 hfCursor = SimulateExtractionConsumed(*dataA);

    auto* xf = worldA.GetComponentForWrite<Components::WorldTransform>(modA);
    ASSERT_NE(xf, nullptr);
    xf->Position.X = -20.0f;
    xf->Position.Z = -35.0f;

    systemA.Update(worldA, 1.0f / 60.0f);

    // The second bake must be region-scoped: the dirty rect recorded after
    // the consumer's cursor is a proper sub-rect (both modifier positions
    // are well inside the terrain).
    ASSERT_TRUE(dataA->HeightfieldDirtyLog.CollectSince(hfCursor, hfRegion));
    EXPECT_GT(hfRegion.MinX, 0);
    EXPECT_GT(hfRegion.MinZ, 0);
    EXPECT_LT(hfRegion.MaxX, static_cast<int32>(kHeightmapDim));
    EXPECT_LT(hfRegion.MaxZ, static_cast<int32>(kHeightmapDim));

    // Terrain B: fresh full bake of the FINAL modifier state.
    const TerrainHandle handleB = CreateBakedTerrain(svc);
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);

    ECS::World worldB;
    CreateTerrainEntity(worldB, handleB);
    CreateFlattenModifier(worldB, -20.0f, -35.0f, 20.0f);

    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    // Heightfields bit-identical everywhere.
    ASSERT_EQ(dataA->Heightfield.GetWidth(), dataB->Heightfield.GetWidth());
    ASSERT_EQ(dataA->Heightfield.GetHeight(), dataB->Heightfield.GetHeight());
    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)));

    // Splatmaps bit-identical everywhere.
    ASSERT_EQ(dataA->Splatmap.size(), dataB->Splatmap.size());
    ASSERT_FALSE(dataA->Splatmap.empty());
    EXPECT_EQ(0, std::memcmp(dataA->Splatmap.data(), dataB->Splatmap.data(),
                             dataA->Splatmap.size()));
}

// Interactive geometry-drag coalescing: while the editor signals a transform
// drag (SetInteractiveModifierEdit), the expensive per-frame full-footprint
// re-bake is deferred — the heightfield must NOT change across the deferred
// frames — and the settle bake on release must land the final position
// byte-identically to a fresh full bake. This is the core symptom-2 fix: a
// gizmo drag of a modifier re-baked old∪new every frame (single-digit fps).
TEST(TerrainRegionBake, InteractiveGeometryDragDefersThenSettleMatchesFullBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handleA = CreateBakedTerrain(svc);
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTerrainEntity(worldA, handleA);
    auto modA = CreateFlattenModifier(worldA, 30.0f, 40.0f, 20.0f);

    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f); // initial bake at the start position

    // Snapshot the baked heightfield; the deferred drag frames must not touch it.
    std::vector<float32> heightsAtDragStart(
        dataA->Heightfield.GetRawSamples(),
        dataA->Heightfield.GetRawSamples() + dataA->Heightfield.GetSampleCount());
    const uint64 versionAtDragStart = dataA->HeightfieldVersion;

    // Drag: several intermediate positions while the interactive flag is set.
    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::TransformGizmo, true);
    const std::array<std::pair<float32, float32>, 3> dragPath = {{
        {10.0f, 10.0f}, {-10.0f, 5.0f}, {-20.0f, -35.0f}}};
    for (const auto& [px, pz] : dragPath)
    {
        auto* xf = worldA.GetComponentForWrite<Components::WorldTransform>(modA);
        ASSERT_NE(xf, nullptr);
        xf->Position.X = px;
        xf->Position.Z = pz;
        systemA.Update(worldA, 1.0f / 60.0f);

        // Deferred: the terrain still reflects the pre-drag bake — no re-bake ran.
        EXPECT_EQ(dataA->HeightfieldVersion, versionAtDragStart)
            << "an interactive drag frame re-baked instead of deferring";
        EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(), heightsAtDragStart.data(),
                                 heightsAtDragStart.size() * sizeof(float32)))
            << "an interactive drag frame mutated the heightfield instead of deferring";
    }

    // Release: the settle bake runs and lands the final position. It reads the last drag frame's gather.
    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::TransformGizmo, false);
    const uint64 gathersBeforeRelease = TerrainModifierSystem::GetGatherCount();
    systemA.Update(worldA, 1.0f / 60.0f);
    EXPECT_GT(dataA->HeightfieldVersion, versionAtDragStart) << "settle bake did not run on release";
    EXPECT_EQ(TerrainModifierSystem::GetGatherCount(), gathersBeforeRelease)
        << "the settle bake gathered the unchanged modifiers again";

    // Reference: a fresh full bake of the final position.
    const TerrainHandle handleB = CreateBakedTerrain(svc);
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);

    ECS::World worldB;
    CreateTerrainEntity(worldB, handleB);
    CreateFlattenModifier(worldB, -20.0f, -35.0f, 20.0f);
    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    // The settled terrain is byte-identical to per-frame baking of the final state.
    ASSERT_EQ(dataA->Heightfield.GetSampleCount(), dataB->Heightfield.GetSampleCount());
    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)));
    ASSERT_EQ(dataA->Splatmap.size(), dataB->Splatmap.size());
    ASSERT_FALSE(dataA->Splatmap.empty());
    EXPECT_EQ(0, std::memcmp(dataA->Splatmap.data(), dataB->Splatmap.data(),
                             dataA->Splatmap.size()));
}

// Edge case: an interactive drag that returns the modifier to its pre-drag
// position leaves nothing to bake on release — the settle path must recognise
// the nil net change (hash unchanged), skip the bake, and clear its pending
// state so the terrain stays byte-identical and the gate goes quiet.
TEST(TerrainRegionBake, InteractiveDragReturnedToStartSettleIsNoOp)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handle = CreateBakedTerrain(svc);
    auto* data = svc.GetTerrainData(handle);
    ASSERT_NE(data, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handle);
    auto mod = CreateFlattenModifier(world, 30.0f, 40.0f, 20.0f);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // initial bake at (30,40)
    const uint64 versionAfterBake = data->HeightfieldVersion;
    std::vector<float32> heights(
        data->Heightfield.GetRawSamples(),
        data->Heightfield.GetRawSamples() + data->Heightfield.GetSampleCount());

    // Drag away and back to the start.
    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::TransformGizmo, true);
    for (const auto& [px, pz] : std::array<std::pair<float32, float32>, 3>{{
             {-20.0f, -35.0f}, {5.0f, 5.0f}, {30.0f, 40.0f}}})
    {
        auto* xf = world.GetComponentForWrite<Components::WorldTransform>(mod);
        ASSERT_NE(xf, nullptr);
        xf->Position.X = px;
        xf->Position.Z = pz;
        system.Update(world, 1.0f / 60.0f);
    }
    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::TransformGizmo, false);
    system.Update(world, 1.0f / 60.0f); // settle: net change is nil → no bake

    EXPECT_EQ(data->HeightfieldVersion, versionAfterBake) << "a nil-net drag re-baked on release";
    EXPECT_EQ(0, std::memcmp(data->Heightfield.GetRawSamples(), heights.data(),
                             heights.size() * sizeof(float32)));

    // A following idle tick must stay quiet (pending state cleared, gate quiet).
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(data->HeightfieldVersion, versionAfterBake);
}

// Live-preview throttle: while the editor signals a transform drag, the modifier
// system re-bakes the affected region at a bounded wall-clock cadence so the
// modifier's effect updates live as it moves (the fix for "delayed until movement
// finished — no preview"). Drive a deterministic injected clock past the pinned
// interval mid-drag and assert (b) at least one preview re-baked BEFORE release,
// and that the settled terrain after N throttled previews is byte-identical to a
// fresh full bake of the final position (previews must not perturb the release).
TEST(TerrainRegionBake, InteractiveDragThrottledPreviewLandsBeforeReleaseAndSettleMatches)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handleA = CreateBakedTerrain(svc);
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTerrainEntity(worldA, handleA);
    auto modA = CreateFlattenModifier(worldA, 30.0f, 40.0f, 20.0f);

    TerrainModifierSystem systemA;
    // Deterministic throttle: injected clock + a pinned 100 ms interval so the
    // adaptive backoff can't move it (no sleeping, no wall-clock flakiness).
    systemA.SetPreviewClockForTests(std::chrono::steady_clock::time_point{});
    systemA.SetPreviewIntervalForTests(100.0f);
    systemA.Update(worldA, 1.0f / 60.0f); // initial bake at the start position

    const uint64 versionAtDragStart = dataA->HeightfieldVersion;

    // Drag across several positions, advancing the clock 60 ms/frame so a preview
    // lands roughly every other frame.
    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::TransformGizmo, true);
    const std::array<std::pair<float32, float32>, 6> dragPath = {{
        {20.0f, 30.0f}, {10.0f, 20.0f}, {0.0f, 10.0f},
        {-10.0f, 0.0f}, {-20.0f, -20.0f}, {-30.0f, -40.0f}}};
    bool sawMidDragBake = false;
    for (const auto& [px, pz] : dragPath)
    {
        auto* xf = worldA.GetComponentForWrite<Components::WorldTransform>(modA);
        ASSERT_NE(xf, nullptr);
        xf->Position.X = px;
        xf->Position.Z = pz;
        systemA.AdvancePreviewClockForTests(60.0f);
        systemA.Update(worldA, 1.0f / 60.0f);
        if (dataA->HeightfieldVersion != versionAtDragStart)
            sawMidDragBake = true;
    }

    // Oracle (b): a live preview re-baked the terrain BEFORE release.
    EXPECT_TRUE(sawMidDragBake) << "no live preview landed during the drag";
    EXPECT_GE(systemA.GetDragPreviewBakeCountForTests(), 1u);
    EXPECT_GT(dataA->HeightfieldVersion, versionAtDragStart);

    // Release: the settle bake lands the final position.
    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::TransformGizmo, false);
    systemA.Update(worldA, 1.0f / 60.0f);

    // Reference: a fresh full bake of the final position.
    const TerrainHandle handleB = CreateBakedTerrain(svc);
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);
    ECS::World worldB;
    CreateTerrainEntity(worldB, handleB);
    CreateFlattenModifier(worldB, -30.0f, -40.0f, 20.0f);
    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    // The settled terrain (after N throttled previews) is byte-identical to
    // per-frame baking of the final state — previews preserve the settle oracle.
    ASSERT_EQ(dataA->Heightfield.GetSampleCount(), dataB->Heightfield.GetSampleCount());
    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)));
    ASSERT_EQ(dataA->Splatmap.size(), dataB->Splatmap.size());
    ASSERT_FALSE(dataA->Splatmap.empty());
    EXPECT_EQ(0, std::memcmp(dataA->Splatmap.data(), dataB->Splatmap.data(),
                             dataA->Splatmap.size()));
}

// Oracle (c): the throttle bounds preview bakes to elapsed/interval + 1. Drive a
// continuous ~60 fps drag (16 ms/frame) for a known span against a pinned 100 ms
// interval; the number of preview re-bakes must not exceed the throttle budget
// (i.e. the drag never re-bakes every frame — the #530 collapse guard), yet at
// least one preview must land.
TEST(TerrainRegionBake, InteractiveDragThrottleBoundsPreviewCount)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handle = CreateBakedTerrain(svc);
    auto* data = svc.GetTerrainData(handle);
    ASSERT_NE(data, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handle);
    auto mod = CreateFlattenModifier(world, 0.0f, 0.0f, 20.0f);

    TerrainModifierSystem system;
    constexpr float32 kIntervalMs = 100.0f;
    system.SetPreviewClockForTests(std::chrono::steady_clock::time_point{});
    system.SetPreviewIntervalForTests(kIntervalMs);
    system.Update(world, 1.0f / 60.0f); // initial bake

    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::TransformGizmo, true);
    constexpr int32 kFrames = 30;
    constexpr float32 kFrameMs = 16.0f; // ~60 fps drag frame budget
    float32 x = 0.0f;
    for (int32 i = 0; i < kFrames; ++i)
    {
        x += 3.0f;
        auto* xf = world.GetComponentForWrite<Components::WorldTransform>(mod);
        ASSERT_NE(xf, nullptr);
        xf->Position.X = x;
        system.AdvancePreviewClockForTests(kFrameMs);
        system.Update(world, 1.0f / 60.0f);
    }

    const float32 totalElapsedMs = static_cast<float32>(kFrames) * kFrameMs;
    const uint32 maxBakes = static_cast<uint32>(totalElapsedMs / kIntervalMs) + 1u;
    EXPECT_LE(system.GetDragPreviewBakeCountForTests(), maxBakes)
        << "throttle exceeded elapsed/interval + 1 (would re-collapse the drag fps)";
    EXPECT_GE(system.GetDragPreviewBakeCountForTests(), 1u)
        << "throttle starved the drag of any live preview";
}

// The same oracle for a SURFACE RULES condition band, which is what the
// Inspector's two-handle band widget drags.
//
// It is a separate test from the gizmo one above because nothing about the
// coalescing branch was obviously true for it: the branch is gated on
// `anyGeometryChange && !anyPayloadChange && !fullBake`, and a rules edit moves
// no transform, writes no payload, and sits on a GLOBAL volume whose bounds are
// infinite. It reaches the branch by a different route at every one of those
// three — a re-parameterized modifier (its geometry hash folds every authored
// rule field), no payload version bump, and an infinite dirty rect that is still
// a REGION rect rather than a full bake. If any of the three stopped holding,
// dragging a band would re-bake the world once per mouse-move and this is the
// only thing that would say so.
//
// Red arm: with the throttle absent the count is one per frame — 30 against a
// budget of 5 — so a regression fails on the bound, not on a tolerance.
TEST(TerrainRegionBake, InteractiveRulesBandDragThrottleBoundsPreviewCount)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handle = CreateBakedTerrain(svc);
    auto* data = svc.GetTerrainData(handle);
    ASSERT_NE(data, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handle);
    auto mod = CreateGlobalRulesModifier(world);

    TerrainModifierSystem system;
    constexpr float32 kIntervalMs = 100.0f;
    system.SetPreviewClockForTests(std::chrono::steady_clock::time_point{});
    system.SetPreviewIntervalForTests(kIntervalMs);
    system.Update(world, 1.0f / 60.0f); // initial bake establishes the baseline snapshot

    // The Inspector's source, not the gizmo's — this is the arm the band widget
    // holds for the duration of its drag.
    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::InspectorDrag, true);

    constexpr int32 kFrames = 30;
    constexpr float32 kFrameMs = 16.0f; // ~60 fps drag frame budget
    float32 low = 0.2f;
    for (int32 i = 0; i < kFrames; ++i)
    {
        // One mouse-move's worth of handle travel, written the way the widget's
        // preview writes it: straight onto the component column.
        low += 0.005f;
        auto* rules = world.GetComponentForWrite<Components::TerrainSurfaceRulesEffect>(mod);
        ASSERT_NE(rules, nullptr);
        rules->Rules[0].Conditions[0].Min = low;
        system.AdvancePreviewClockForTests(kFrameMs);
        system.Update(world, 1.0f / 60.0f);
    }

    const float32 totalElapsedMs = static_cast<float32>(kFrames) * kFrameMs;
    const uint32 maxBakes = static_cast<uint32>(totalElapsedMs / kIntervalMs) + 1u;
    EXPECT_LE(system.GetDragPreviewBakeCountForTests(), maxBakes)
        << "a rules band drag re-baked more often than the preview cadence allows - it is "
           "missing the coalescing branch, so every mouse-move re-bakes every resident tile";
    EXPECT_GE(system.GetDragPreviewBakeCountForTests(), 1u)
        << "throttle starved the band drag of any live preview";

    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::InspectorDrag, false);
}

// SF2's gate: the throttle has to cover EVERY control that moves the bake hash,
// not just the band. Rule Strength is folded into HashModifierState exactly like
// a condition's Min/Max, so dragging the Strength slider on a Global volume
// dirties every resident tile per mouse-move — the same R3 the band arm closes,
// reached through a different widget.
//
// Written against Strength rather than the band deliberately: the band was the
// one control the first implementation wrapped, so a test that only drove it
// could not have caught the four rows that went through their own unwrapped
// handlers.
TEST(TerrainRegionBake, InteractiveRuleStrengthDragThrottleBoundsPreviewCount)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handle = CreateBakedTerrain(svc);
    ASSERT_NE(svc.GetTerrainData(handle), nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handle);
    auto mod = CreateGlobalRulesModifier(world);

    TerrainModifierSystem system;
    constexpr float32 kIntervalMs = 100.0f;
    system.SetPreviewClockForTests(std::chrono::steady_clock::time_point{});
    system.SetPreviewIntervalForTests(kIntervalMs);
    system.Update(world, 1.0f / 60.0f);

    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::InspectorDrag, true);

    constexpr int32 kFrames = 30;
    constexpr float32 kFrameMs = 16.0f;
    float32 strength = 1.0f;
    for (int32 i = 0; i < kFrames; ++i)
    {
        strength -= 0.02f; // one mouse-move of the Strength slider
        auto* rules = world.GetComponentForWrite<Components::TerrainSurfaceRulesEffect>(mod);
        ASSERT_NE(rules, nullptr);
        rules->Rules[0].Strength = strength;
        system.AdvancePreviewClockForTests(kFrameMs);
        system.Update(world, 1.0f / 60.0f);
    }

    const uint32 maxBakes =
        static_cast<uint32>((static_cast<float32>(kFrames) * kFrameMs) / kIntervalMs) + 1u;
    EXPECT_LE(system.GetDragPreviewBakeCountForTests(), maxBakes)
        << "a Strength drag re-baked more often than the preview cadence allows - its row is "
           "not holding the throttle arm, so every mouse-move re-bakes every resident tile";
    EXPECT_GE(system.GetDragPreviewBakeCountForTests(), 1u)
        << "throttle starved the Strength drag of any live preview";

    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::InspectorDrag, false);
}

// The regression the source-keyed signal exists for.
//
// SceneViewController writes the TransformGizmo source EVERY frame from the
// gizmo's live state — false on all the frames an Inspector drag is running.
// While the signal was one shared bool, an Inspector arming it was therefore
// cleared on the very next frame and the drag re-baked at frame rate anyway:
// the coalescing was reachable in principle and unreachable in practice.
TEST(TerrainRegionBake, GizmoSourceDoesNotClearAnInspectorDragArm)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    using Source = TerrainECS::TerrainService::InteractiveEditSource;

    EXPECT_FALSE(svc.IsInteractiveModifierEdit()) << "default must leave bakes immediate";

    svc.SetInteractiveModifierEdit(Source::InspectorDrag, true);
    EXPECT_TRUE(svc.IsInteractiveModifierEdit());

    // The scene view's every-frame write of its own idle state.
    svc.SetInteractiveModifierEdit(Source::TransformGizmo, false);
    EXPECT_TRUE(svc.IsInteractiveModifierEdit())
        << "the gizmo's idle write cleared an Inspector drag's arm - the two sources are "
           "sharing one bit again";

    // And the converse, so neither source is merely being ignored.
    svc.SetInteractiveModifierEdit(Source::TransformGizmo, true);
    svc.SetInteractiveModifierEdit(Source::InspectorDrag, false);
    EXPECT_TRUE(svc.IsInteractiveModifierEdit());

    svc.SetInteractiveModifierEdit(Source::TransformGizmo, false);
    EXPECT_FALSE(svc.IsInteractiveModifierEdit())
        << "releasing every source must return the terrain to immediate bakes";
}

// A height edit that grows the height range region-splats only the touched rect, and the
// result is byte-identical to a fresh full bake in one frame: the rules read meters.
TEST(TerrainRegionBake, SingleDiscreteRangeShiftRegionBakeMatchesFullBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handleA = CreateBakedTerrain(svc);
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);
    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTerrainEntity(worldA, handleA);
    auto modA = CreateFlattenModifier(worldA, 40.0f, 40.0f, 20.0f); // norm 0.3125 — in band
    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f); // full bake commits the in-band range
    ASSERT_TRUE(dataA->HeightRangeValid);

    // TargetHeight 200 > HeightScale (64) escapes the [0,1] procedural band, so the
    // region edit grows the global max past the committed range.
    auto* fmA = worldA.GetComponentForWrite<Components::TerrainFlattenEffect>(modA);
    ASSERT_NE(fmA, nullptr);
    fmA->TargetHeight = 200.0f;
    dataA->SplatmapFullDirty = false;
    systemA.Update(worldA, 1.0f / 60.0f); // region height bake + region splat
    EXPECT_FALSE(dataA->SplatmapFullDirty) << "a range shift re-splatted the whole map";
    EXPECT_FLOAT_EQ(dataA->HeightRangeMaxH, 200.0f / kHeightScale) << "the height range did not follow the edit";

    const TerrainHandle handleB = CreateBakedTerrain(svc);
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);
    ECS::World worldB;
    RegisterModifierLifecycleEvents(worldB);
    CreateTerrainEntity(worldB, handleB);
    CreateFlattenModifier(worldB, 40.0f, 40.0f, 200.0f);
    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    ASSERT_EQ(dataA->Heightfield.GetSampleCount(), dataB->Heightfield.GetSampleCount());
    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)))
        << "region-bake heightfield != full bake";
    ASSERT_EQ(dataA->Splatmap.size(), dataB->Splatmap.size());
    ASSERT_FALSE(dataA->Splatmap.empty());
    EXPECT_EQ(0, std::memcmp(dataA->Splatmap.data(), dataB->Splatmap.data(), dataA->Splatmap.size()))
        << "discrete range-shift region bake splat != full bake";
}

// The default surface rules of a flat whole-map terrain, placed in meters over the nominal
// band [0, HeightScale]. A lowering edit leaves the ground it does not reach with its material.
TEST(TerrainRegionBake, ALoweringEditOnAFlatTerrainLeavesUntouchedGroundUnchanged)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handle = CreateBakedTerrainWithBase(svc, Components::TerrainBaseSource::Flat, GUID{});
    auto* data = svc.GetTerrainData(handle);
    ASSERT_NE(data, nullptr);
    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);
    const ECS::EntityHandle rules = world.CreateEntity();
    Components::TerrainModifierVolume globalVolume{};
    globalVolume.Shape = Components::TerrainVolumeShape::Global;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(rules, globalVolume);
    world.AddComponentImmediate<Components::TerrainSurfaceRulesEffect>(
        rules, MakeDefaultTerrainSurfaceRules(0.0f, data->Config.HeightScale));
    world.AddComponentImmediate<Components::WorldTransform>(rules, Components::WorldTransform{});
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    // A texel in the far corner, outside the edit below and its falloff.
    constexpr std::size_t kUntouchedTexel = (2u * kHeightmapDim + 2u) * 4u;
    ASSERT_GT(data->Splatmap.size(), kUntouchedTexel + 3u);
    const std::array<uint8, 4> before{data->Splatmap[kUntouchedTexel], data->Splatmap[kUntouchedTexel + 1],
                                      data->Splatmap[kUntouchedTexel + 2], data->Splatmap[kUntouchedTexel + 3]};
    ASSERT_EQ(before[kDefaultGrassSlot], 255u) << "the flat ground before the edit is not grass";

    constexpr float32 kValleyHeight = -8.0f;
    CreateFlattenModifier(world, 40.0f, 40.0f, kValleyHeight);
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    ASSERT_LT(data->Heightfield.GetSample(kHeightmapDim / 2u + 20u, kHeightmapDim / 2u + 20u), 0.0f)
        << "the edit did not lower the ground";

    EXPECT_FLOAT_EQ(data->HeightRangeMinH, kValleyHeight / kHeightScale);
    EXPECT_FLOAT_EQ(data->HeightRangeMaxH, 1.0f) << "the range top is not the nominal band's top";
    const std::array<uint8, 4> after{data->Splatmap[kUntouchedTexel], data->Splatmap[kUntouchedTexel + 1],
                                     data->Splatmap[kUntouchedTexel + 2], data->Splatmap[kUntouchedTexel + 3]};
    EXPECT_EQ(after, before) << "untouched ground changed material (snow weight "
                             << static_cast<int>(after[kDefaultSnowSlot]) << ")";

    // A raise inside the range does not move it, and the bake takes the region splat.
    data->SplatmapFullDirty = false;
    CreateFlattenModifier(world, -40.0f, 40.0f, 16.0f);
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_FLOAT_EQ(data->HeightRangeMaxH, 1.0f);
    EXPECT_FALSE(data->SplatmapFullDirty) << "an edit re-splatted the whole map";
}

// An interactive drag that lifts the height range region-splats each throttled preview, and
// the settled splat is byte-identical to a fresh full bake.
TEST(TerrainRegionBake, SingleInteractiveRangeShiftSettlesToFullBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handleA = CreateBakedTerrain(svc);
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);
    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTerrainEntity(worldA, handleA);
    auto modA = CreateFlattenModifier(worldA, 40.0f, 40.0f, 20.0f); // in-band start
    TerrainModifierSystem systemA;
    // Deterministic throttle: injected clock + pinned interval so a preview lands
    // when we advance the clock past it.
    systemA.SetPreviewClockForTests(std::chrono::steady_clock::time_point{});
    systemA.SetPreviewIntervalForTests(50.0f);
    systemA.Update(worldA, 1.0f / 60.0f); // full bake commits the in-band range
    ASSERT_TRUE(dataA->HeightRangeValid);

    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::TransformGizmo, true);
    // Rising-edge drag frame: raises the target out of band. The first bake-worthy
    // drag frame defers once (baseline) without baking.
    {
        auto* fm = worldA.GetComponentForWrite<Components::TerrainFlattenEffect>(modA);
        ASSERT_NE(fm, nullptr);
        fm->TargetHeight = 120.0f; // norm 1.875 -> shifts the max
    }
    systemA.AdvancePreviewClockForTests(60.0f);
    systemA.Update(worldA, 1.0f / 60.0f);

    // Next frame past the interval: a live preview bakes and grows the range.
    {
        auto* fm = worldA.GetComponentForWrite<Components::TerrainFlattenEffect>(modA);
        fm->TargetHeight = 200.0f; // norm 3.125 -> grows the max further
    }
    systemA.AdvancePreviewClockForTests(60.0f);
    systemA.Update(worldA, 1.0f / 60.0f);
    EXPECT_GE(systemA.GetDragPreviewBakeCountForTests(), 1u) << "no live preview baked mid-drag";

    // Release + quiescent frames: the settle bake runs.
    svc.SetInteractiveModifierEdit(
        TerrainECS::TerrainService::InteractiveEditSource::TransformGizmo, false);
    for (int i = 0; i < 5; ++i)
        systemA.Update(worldA, 1.0f / 60.0f);

    // Reference: a fresh full bake of the FINAL modifier state.
    const TerrainHandle handleB = CreateBakedTerrain(svc);
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);
    ECS::World worldB;
    RegisterModifierLifecycleEvents(worldB);
    CreateTerrainEntity(worldB, handleB);
    CreateFlattenModifier(worldB, 40.0f, 40.0f, 200.0f);
    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    ASSERT_EQ(dataA->Heightfield.GetSampleCount(), dataB->Heightfield.GetSampleCount());
    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)))
        << "settled heightfield != full bake";
    ASSERT_EQ(dataA->Splatmap.size(), dataB->Splatmap.size());
    ASSERT_FALSE(dataA->Splatmap.empty());
    EXPECT_EQ(0, std::memcmp(dataA->Splatmap.data(), dataB->Splatmap.data(), dataA->Splatmap.size()))
        << "settled splat != full bake";
}

// Removing the last modifier must region-reset to the base terrain and match
// a never-modified terrain exactly.
TEST(TerrainRegionBake, ModifierRemovalRestoresBaseTerrain)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handleA = CreateBakedTerrain(svc);
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);

    // Reference: an untouched baked terrain.
    const TerrainHandle handleB = CreateBakedTerrain(svc);
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handleA);
    auto mod = CreateFlattenModifier(world, 30.0f, 40.0f, 20.0f);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    const uint64 hfCursor = SimulateExtractionConsumed(*dataA);

    world.DestroyEntityImmediate(mod);
    world.SwapLifecycleEvents(); // engine tick's per-frame swap: surface Removed<T>
    system.Update(world, 1.0f / 60.0f);

    DirtyRegionLog::Region hfRegion;
    EXPECT_TRUE(dataA->HeightfieldDirtyLog.CollectSince(hfCursor, hfRegion));
    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)));
    ASSERT_EQ(dataA->Splatmap.size(), dataB->Splatmap.size());
    EXPECT_EQ(0, std::memcmp(dataA->Splatmap.data(), dataB->Splatmap.data(),
                             dataA->Splatmap.size()));
}

// The GPU splat upload may ride the height-rect band only after a REGION splat re-bake.
// A full re-bake (ResetSplatmapAndCommitRange) sets SplatmapFullDirty for a full-texture
// upload. The first bake is full; a range-growing height edit and a paint edit are regions.
TEST(TerrainRegionBake, FullSplatRegenFlagsFullDirtyRegionRegenDoesNot)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handle = CreateBakedTerrain(svc);
    auto* data = svc.GetTerrainData(handle);
    ASSERT_NE(data, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handle);
    auto mod = CreateFlattenModifier(world, 30.0f, 40.0f, 20.0f);
    auto paintEntity = world.CreateEntity();
    {
        Components::TerrainModifierVolume paintVol{};
        paintVol.Shape = Components::TerrainVolumeShape::Circle;
        paintVol.Radius = 20.0f;
        paintVol.Falloff = 5.0f;
        world.AddComponentImmediate<Components::TerrainModifierVolume>(paintEntity, paintVol);

        Components::TerrainPaintLayerEffect paint{};
        paint.LayerIndex = 1;
        paint.Strength = 0.8f;
        world.AddComponentImmediate<Components::TerrainPaintLayerEffect>(paintEntity, paint);
        Components::WorldTransform xf{};
        xf.Position.X = -30.0f;
        xf.Position.Z = -30.0f;
        world.AddComponentImmediate<Components::WorldTransform>(paintEntity, xf);
    }

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // initial bake — full regen
    EXPECT_TRUE(data->SplatmapFullDirty) << "initial full bake must force a full-texture upload";
    data->SplatmapDirty = false; // extraction consumed
    data->SplatmapFullDirty = false;

    // A height edit above the noise maximum grows the global max; the splat rules read
    // meters, so the splat regen stays a region and the banded upload stays legal.
    world.GetComponentForWrite<Components::TerrainFlattenEffect>(mod)->TargetHeight = 100.0f;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(data->SplatmapDirty);
    EXPECT_FALSE(data->SplatmapFullDirty) << "a range-growing height edit must region-splat";
    data->SplatmapDirty = false;
    data->SplatmapFullDirty = false;

    // Paint-only edit → region splat regen → the banded upload stays legal.
    world.GetComponentForWrite<Components::TerrainPaintLayerEffect>(paintEntity)->Strength = 0.5f;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(data->SplatmapDirty);
    EXPECT_FALSE(data->SplatmapFullDirty) << "region splat regen must not force a full upload";
}

// A paint-only (splatmap) modifier change must not touch the heightfield: no
// HeightfieldVersion bump (which would re-cook the physics collider every
// paint-drag frame), no height re-bake — while the splatmap still matches a
// fresh full bake of the final state.
TEST(TerrainRegionBake, PaintOnlyChangeDoesNotBumpHeightfieldVersion)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handleA = CreateBakedTerrain(svc);
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTerrainEntity(worldA, handleA);
    auto paintEntity = worldA.CreateEntity();
    {
        Components::TerrainModifierVolume paintVol{};
        paintVol.Shape = Components::TerrainVolumeShape::Circle;
        paintVol.Radius = 25.0f;
        paintVol.Falloff = 8.0f;
        worldA.AddComponentImmediate<Components::TerrainModifierVolume>(paintEntity, paintVol);

        Components::TerrainPaintLayerEffect paint{};
        paint.LayerIndex = 1;
        paint.Strength = 0.9f;
        worldA.AddComponentImmediate<Components::TerrainPaintLayerEffect>(paintEntity, paint);
        Components::WorldTransform xf{};
        xf.Position.X = 30.0f;
        xf.Position.Z = 40.0f;
        worldA.AddComponentImmediate<Components::WorldTransform>(paintEntity, xf);
    }

    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f); // initial bake (full)
    const uint64 hfCursor = SimulateExtractionConsumed(*dataA);

    const uint64 versionAfterFirstBake = dataA->HeightfieldVersion;
    std::vector<float32> heightsBefore(
        dataA->Heightfield.GetRawSamples(),
        dataA->Heightfield.GetRawSamples() + dataA->Heightfield.GetSampleCount());

    // Move the paint stamp (a paint drag).
    auto* xf = worldA.GetComponentForWrite<Components::WorldTransform>(paintEntity);
    ASSERT_NE(xf, nullptr);
    xf->Position.X = -20.0f;
    xf->Position.Z = -35.0f;

    systemA.Update(worldA, 1.0f / 60.0f);

    // No heightfield side effects.
    EXPECT_EQ(dataA->HeightfieldVersion, versionAfterFirstBake);
    DirtyRegionLog::Region hfRegion;
    EXPECT_FALSE(dataA->HeightfieldDirtyLog.CollectSince(hfCursor, hfRegion));
    EXPECT_TRUE(dataA->SplatmapDirty);
    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(), heightsBefore.data(),
                             heightsBefore.size() * sizeof(float32)));

    // Splatmap still matches a fresh full bake of the final state.
    const TerrainHandle handleB = CreateBakedTerrain(svc);
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);

    ECS::World worldB;
    CreateTerrainEntity(worldB, handleB);
    {
        auto e = worldB.CreateEntity();
        Components::TerrainModifierVolume paintVol{};
        paintVol.Shape = Components::TerrainVolumeShape::Circle;
        paintVol.Radius = 25.0f;
        paintVol.Falloff = 8.0f;
        worldB.AddComponentImmediate<Components::TerrainModifierVolume>(e, paintVol);

        Components::TerrainPaintLayerEffect paint{};
        paint.LayerIndex = 1;
        paint.Strength = 0.9f;
        worldB.AddComponentImmediate<Components::TerrainPaintLayerEffect>(e, paint);
        Components::WorldTransform bxf{};
        bxf.Position.X = -20.0f;
        bxf.Position.Z = -35.0f;
        worldB.AddComponentImmediate<Components::WorldTransform>(e, bxf);
    }

    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    ASSERT_EQ(dataA->Splatmap.size(), dataB->Splatmap.size());
    EXPECT_EQ(0, std::memcmp(dataA->Splatmap.data(), dataB->Splatmap.data(),
                             dataA->Splatmap.size()));
}

// The extraction-side normal regen: patching the region (padded by the
// central-difference radius) over an outdated normalmap must reproduce a full
// regeneration bit-exactly.
TEST(TerrainRegionBake, NormalmapRegionMatchesFull)
{
    Terrain::HeightfieldData hf(65, 65);
    hf.FillWithNoise(4.0f, 1.0f, 5, 7);

    std::vector<uint8> normalmap;
    uint32 w = 0, h = 0;
    GenerateNormalmapFromHeightfield(hf, 128.0f, 128.0f, 32.0f, normalmap, w, h);
    ASSERT_EQ(w, 65u);
    ASSERT_EQ(h, 65u);

    // Mutate heights inside a sub-rect (the "modifier bake region").
    constexpr int32 kMinX = 20, kMaxX = 40, kMinZ = 10, kMaxZ = 30;
    for (int32 z = kMinZ; z <= kMaxZ; ++z)
        for (int32 x = kMinX; x <= kMaxX; ++x)
            hf.SetSample(static_cast<uint32>(x), static_cast<uint32>(z),
                         hf.GetSample(static_cast<uint32>(x), static_cast<uint32>(z)) + 0.25f);

    // Reference: full regeneration from the mutated heights.
    std::vector<uint8> fullMap;
    uint32 fw = 0, fh = 0;
    GenerateNormalmapFromHeightfield(hf, 128.0f, 128.0f, 32.0f, fullMap, fw, fh);

    // Region patch of the outdated map, padded by 1 for central differences.
    GenerateNormalmapRegionFromHeightfield(hf, 128.0f, 128.0f, 32.0f, normalmap,
                                           kMinX - 1, kMinZ - 1, kMaxX + 1, kMaxZ + 1);

    ASSERT_EQ(normalmap.size(), fullMap.size());
    EXPECT_EQ(0, std::memcmp(normalmap.data(), fullMap.data(), normalmap.size()));
}

// The region reset must clear EXACTLY its rect and nothing else. Zeroing IS the
// unbaked base now, so an off-by-one here never shows up as a wrong colour — it
// silently erases material the rules bake placed outside the dirty rect, or
// leaves stale weights inside it. Seeded with a non-zero pattern, because a reset
// checked against an already-zero buffer proves nothing.
// WHY THE UNBAKED BASE IS ZERO, as an assertion rather than a comment.
//
// CompositeSplatTexel ADDS a row's weight into the texel and then renormalizes the
// whole texel. So whatever the base already holds stays in the denominator forever:
// with a channel-0-full base, a row asking for ALL of channel 2 at weight 1 lands as
// [1,0,1,0] and renormalizes to 50/50 - a fully-dirt slope reads half grass, and no
// later row can undo it (the next row only adds another term to the same sum).
//
// Zero is the only base that lets a row mean what it says. This is the cheapest place
// that decision can fail, and it fails LOUDLY here rather than as a washed-out look
// nobody can source.
TEST(TerrainRegionBake, AFullWeightRowReachesItsChannelCompletelyFromTheUnbakedBase)
{
    Terrain::HeightfieldData hf(8, 8);
    std::vector<uint8> splat;
    uint32 w = 0, h = 0;
    ResetSplatmap(hf, splat, w, h);
    ASSERT_EQ(splat.size(), static_cast<size_t>(8) * 8 * 4);

    // One row, full weight, on a channel that is NOT channel 0 - the case a channel-0-full
    // base caps at half.
    constexpr uint32 kLayer = 2;
    uint8* pixel = &splat[0];
    CompositeSplatTexel(pixel, kLayer, 1.0f, /*replace*/ false);

    EXPECT_EQ(pixel[kLayer], 255)
        << "a full-weight row reached only " << static_cast<int>(pixel[kLayer])
        << "/255 of its channel: the base it composited onto is holding weight it should not";
    EXPECT_EQ(pixel[0], 0) << "channel 0 carries weight no row asked for";
    EXPECT_EQ(pixel[1], 0);
    EXPECT_EQ(pixel[3], 0);

    // And a SECOND row on a third channel splits with the first rather than with a phantom
    // base: two full-weight rows are 50/50 between THEMSELVES, which is the intended
    // renormalize, not evidence of a base.
    CompositeSplatTexel(pixel, 1u, 1.0f, /*replace*/ false);
    EXPECT_NEAR(static_cast<int>(pixel[kLayer]), 127, 1);
    EXPECT_NEAR(static_cast<int>(pixel[1]), 127, 1);
    EXPECT_EQ(pixel[0], 0);
}

namespace
{

// The dirt byte of a bare texel after a grass Blend row at `grassWeight` (none at 0), then a full
// dirt Blend row and the remainder fill.
int DirtAfterGrassAt(float32 grassWeight)
{
    std::array<uint8, 4> texel{};
    if (grassWeight > 0.0f)
        CompositeSplatTexel(texel.data(), 0u, grassWeight, /*replace*/ false);
    CompositeSplatTexel(texel.data(), 2u, 1.0f, /*replace*/ false);
    FillSplatRemainder(texel.data());
    return static_cast<int>(texel[2]);
}

} // namespace

// A Blend row at part weight on unbaked ground keeps that weight, and the first material takes
// the remainder. The texel is continuous in a row's weight: where the first live row fades to 0,
// the texel does not jump.
TEST(TerrainRegionBake, ABlendRowKeepsItsWeightAndFadesOutWithoutAStep)
{
    std::array<uint8, 4> pixel{};
    CompositeSplatTexel(pixel.data(), 2u, 0.25f, /*replace*/ false);
    EXPECT_EQ(pixel[2], 63) << "a quarter-weight row was not kept at a quarter";
    FillSplatRemainder(pixel.data());
    EXPECT_EQ(pixel[0], 192) << "the first material did not take the uncovered remainder";
    EXPECT_EQ(pixel[2], 63);

    // Grass fades out as it reaches zero; dirt lands at full weight after it.
    const int withoutGrass = DirtAfterGrassAt(0.0f);
    EXPECT_EQ(withoutGrass, 255);
    for (float32 grassWeight : {0.001f, 0.004f, 0.01f})
        EXPECT_GE(DirtAfterGrassAt(grassWeight), withoutGrass - 3)
            << "dirt stepped from " << withoutGrass << " to " << DirtAfterGrassAt(grassWeight)
            << " as grass weight went from 0 to " << grassWeight;
}

// The surface reads an unwritten texel as the first material. A Replace paint on it must
// blend with that material at the paint's weight, as it does on a texel that holds it.
TEST(TerrainRegionBake, ReplaceOnAnUnwrittenTexelBlendsWithTheFirstMaterial)
{
    uint8 pixel[4] = {0, 0, 0, 0};
    CompositeSplatTexel(pixel, 2u, 0.5f, /*replace*/ true);
    EXPECT_EQ(pixel[0], 127) << "half-weight Dirt did not keep half of the first material";
    EXPECT_EQ(pixel[1], 0);
    EXPECT_EQ(pixel[2], 127);
    EXPECT_EQ(pixel[3], 0);

    uint8 fourthMaterial[4] = {0, 0, 0, 255};
    CompositeSplatTexel(fourthMaterial, 2u, 0.5f, /*replace*/ true);
    EXPECT_EQ(fourthMaterial[0], 0) << "a texel that holds the fourth material read as unwritten";
    EXPECT_EQ(fourthMaterial[3], 127);

    for (uint32 layer = 0; layer < 4; ++layer)
    {
        for (float32 weight : {0.01f, 0.25f, 0.75f, 1.0f})
        {
            uint8 unwritten[4] = {0, 0, 0, 0};
            uint8 written[4] = {255, 0, 0, 0};
            CompositeSplatTexel(unwritten, layer, weight, /*replace*/ true);
            CompositeSplatTexel(written, layer, weight, /*replace*/ true);
            EXPECT_EQ(0, std::memcmp(unwritten, written, 4))
                << "layer " << layer << " weight " << weight;
        }
    }
}

TEST(TerrainRegionBake, SplatmapRegionResetClearsExactlyItsRect)
{
    Terrain::HeightfieldData hf(65, 65);
    hf.FillWithNoise(4.0f, 1.0f, 5, 11);

    std::vector<uint8> splat;
    uint32 w = 0, h = 0;
    ResetSplatmap(hf, splat, w, h);
    ASSERT_EQ(w, 65u);
    ASSERT_EQ(h, 65u);
    ASSERT_EQ(splat.size(), static_cast<size_t>(65) * 65 * 4);

    // A varying non-zero byte per index, so a misplaced clear is detectable rather
    // than masked by a uniform fill.
    for (size_t i = 0; i < splat.size(); ++i)
        splat[i] = static_cast<uint8>((i % 251) + 1);

    constexpr int32 kMinX = 25, kMaxX = 45, kMinZ = 15, kMaxZ = 35;
    ResetSplatmapRegion(hf, splat, kMinX, kMinZ, kMaxX, kMaxZ);

    size_t clearedInside = 0;
    size_t survivedOutside = 0;
    for (int32 z = 0; z < 65; ++z)
        for (int32 x = 0; x < 65; ++x)
        {
            const size_t idx = (static_cast<size_t>(z) * 65 + x) * 4;
            const bool inside = x >= kMinX && x <= kMaxX && z >= kMinZ && z <= kMaxZ;
            const bool zeroed = splat[idx + 0] == 0 && splat[idx + 1] == 0 &&
                                splat[idx + 2] == 0 && splat[idx + 3] == 0;
            clearedInside += (inside && zeroed) ? 1u : 0u;
            survivedOutside += (!inside && !zeroed) ? 1u : 0u;
        }

    const size_t insideCount = static_cast<size_t>(kMaxX - kMinX + 1) *
                               static_cast<size_t>(kMaxZ - kMinZ + 1);
    EXPECT_EQ(clearedInside, insideCount);
    EXPECT_EQ(survivedOutside, static_cast<size_t>(65) * 65 - insideCount);
}

// Steady-state quiescence: with idle (untouched) modifiers, every tick after
// the first must do ZERO bake work. Tile residency is no longer folded into the
// terrain-state hash (that used to turn every frame into a full re-bake + a
// heightfield collider re-cook — the idle-modifier bake loop, 1.4 FPS in the
// editor); quiescence now rests on the per-tile ModifiersApplied flags plus the
// post-apply hash re-baseline. Revision + HeightfieldVersion must stay put idle.
TEST(TerrainRegionBake, TiledIdleModifierDoesNotRebakeEveryTick)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 256.0f;
    cfg.WorldSizeZ = 256.0f;
    cfg.HeightScale = 64.0f;
    cfg.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    auto* tile = svc.LoadTile(handle, TileCoord{0, 0});
    ASSERT_NE(tile, nullptr);
    // The synchronous LoadTile path leaves LodState at Empty; the modifier
    // bake only touches Full tiles (streaming sets Full via SetTileHeightfield).
    tile->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    auto terrainEntity = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = cfg.WorldSizeX;
    terrain.SizeZ = cfg.WorldSizeZ;
    terrain.HeightScale = cfg.HeightScale;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    world.AddComponentImmediate<Components::Terrain>(terrainEntity, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(
        terrainEntity, TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain));
    CreateFlattenModifier(world, 30.0f, 40.0f, 20.0f);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // initial bake applies the modifier

    const uint64 revisionAfterFirstBake = tiled->Revision;
    const uint64 tileVersionAfterFirstBake = tile->HeightfieldVersion;
    ASSERT_GT(revisionAfterFirstBake, 0u);

    // Idle ticks: nothing changed, so no bake may run — Revision and the
    // tile's HeightfieldVersion must not move.
    for (int i = 0; i < 3; ++i)
        system.Update(world, 1.0f / 60.0f);

    EXPECT_EQ(tiled->Revision, revisionAfterFirstBake);
    EXPECT_EQ(tile->HeightfieldVersion, tileVersionAfterFirstBake);
}

// C8 fix-round-3 perf oracle: the tiled global height range is an O(tiles) aggregate of
// cached per-tile min/max — an idle tiled terrain must NOT rescan any tile's samples per
// frame. Pre-fix the range was a full O(all-samples) scan of every resident tile on every
// bake; combined with a per-frame bake trigger that was the tiled-idle fps sink. This
// counts full-tile min/max scans and asserts idle ticks add ZERO (the discriminating
// invariant: a per-frame sample rescan would climb the counter).
TEST(TerrainRegionBake, TiledIdleAddsNoPerFrameHeightScans)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    // Multi-tile terrain so an all-tiles rescan would be visibly larger than a
    // touched-tiles rescan (2048m @ 1/m -> 1024m tiles -> 2x2 = 4 tiles).
    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 2048.0f;
    cfg.WorldSizeZ = 2048.0f;
    cfg.HeightScale = 64.0f;
    cfg.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_GE(tiled->Config.TilesPerAxisX, 2u);
    for (int32 tz = 0; tz < static_cast<int32>(tiled->Config.TilesPerAxisZ); ++tz)
        for (int32 tx = 0; tx < static_cast<int32>(tiled->Config.TilesPerAxisX); ++tx)
        {
            auto* t = svc.LoadTile(handle, TileCoord{tx, tz});
            ASSERT_NE(t, nullptr);
            t->LodState = TileLodState::Full;
        }

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    auto terrainEntity = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = cfg.WorldSizeX;
    terrain.SizeZ = cfg.WorldSizeZ;
    terrain.HeightScale = cfg.HeightScale;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    world.AddComponentImmediate<Components::Terrain>(terrainEntity, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(
        terrainEntity, TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain));
    CreateFlattenModifier(world, 512.0f, 512.0f, 64.0f);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // initial bake — rescans the baked tiles
    const uint64 scansAfterBake = TerrainModifierSystem::GetTileHeightRescanCountForTests();

    // Idle ticks: no input changed, so no bake and NO sample rescans may occur.
    for (int i = 0; i < 5; ++i)
        system.Update(world, 1.0f / 60.0f);

    EXPECT_EQ(TerrainModifierSystem::GetTileHeightRescanCountForTests(), scansAfterBake)
        << "idle tiled terrain rescanned tile heights every frame — O(samples) idle regression";
}

// Stamp-mask parity (E3, design §9.1): a stamp sampling a decoded mask must
// region re-bake bit-identically to a fresh full bake of the final state —
// and the mask must actually shape the displacement (a maskless stamp bakes
// differently).
TEST(TerrainRegionBake, StampMaskRegionBakeMatchesFullBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const GUID maskGuid = GUID::Generate();
    const std::vector<float32> maskTexels = MakeGradientMask(16, 16);

    // Terrain A: masked stamp bake, then a move → region re-bake.
    const TerrainHandle handleA = CreateBakedTerrain(svc);
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTerrainEntity(worldA, handleA);
    auto stampA = CreateStampModifier(worldA, 30.0f, 40.0f, maskGuid);

    TerrainModifierSystem systemA;
    systemA.SeedDecodedStampMaskForTests(maskGuid, maskTexels, 16, 16);
    systemA.Update(worldA, 1.0f / 60.0f); // initial bake (full: no baseline yet)
    const uint64 hfCursor = SimulateExtractionConsumed(*dataA);

    // The mask must have shaped the result: bake a maskless stamp elsewhere
    // and require a different heightfield.
    {
        const TerrainHandle handleC = CreateBakedTerrain(svc);
        auto* dataC = svc.GetTerrainData(handleC);
        ASSERT_NE(dataC, nullptr);
        ECS::World worldC;
        CreateTerrainEntity(worldC, handleC);
        CreateStampModifier(worldC, 30.0f, 40.0f, GUID{});
        TerrainModifierSystem systemC;
        systemC.Update(worldC, 1.0f / 60.0f);
        EXPECT_NE(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                                 dataC->Heightfield.GetRawSamples(),
                                 dataA->Heightfield.GetSampleCount() * sizeof(float32)))
            << "masked stamp must bake differently from a flat (maskless) stamp";
    }

    // Move the stamp → region re-bake over old ∪ new bounds.
    auto* xf = worldA.GetComponentForWrite<Components::WorldTransform>(stampA);
    ASSERT_NE(xf, nullptr);
    xf->Position.X = -20.0f;
    xf->Position.Z = -35.0f;
    systemA.Update(worldA, 1.0f / 60.0f);

    DirtyRegionLog::Region hfRegion;
    ASSERT_TRUE(dataA->HeightfieldDirtyLog.CollectSince(hfCursor, hfRegion));
    EXPECT_GT(hfRegion.MinX, 0);
    EXPECT_GT(hfRegion.MinZ, 0);
    EXPECT_LT(hfRegion.MaxX, static_cast<int32>(kHeightmapDim));
    EXPECT_LT(hfRegion.MaxZ, static_cast<int32>(kHeightmapDim));

    // Terrain B: fresh full bake of the FINAL state, same mask content.
    const TerrainHandle handleB = CreateBakedTerrain(svc);
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);

    ECS::World worldB;
    CreateTerrainEntity(worldB, handleB);
    CreateStampModifier(worldB, -20.0f, -35.0f, maskGuid);

    TerrainModifierSystem systemB;
    systemB.SeedDecodedStampMaskForTests(maskGuid, maskTexels, 16, 16);
    systemB.Update(worldB, 1.0f / 60.0f);

    ASSERT_EQ(dataA->Heightfield.GetSampleCount(), dataB->Heightfield.GetSampleCount());
    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)));
    ASSERT_EQ(dataA->Splatmap.size(), dataB->Splatmap.size());
    ASSERT_FALSE(dataA->Splatmap.empty());
    EXPECT_EQ(0, std::memcmp(dataA->Splatmap.data(), dataB->Splatmap.data(),
                             dataA->Splatmap.size()));
}

// The asset-reload lane: an enqueued invalidation for a referenced mask must
// evict the decoded entry, force a gather past the change gate (no ECS state
// changed), and re-bake with the re-decoded content. Without an AssetManager
// the re-decode negative-caches to flat white — the result must match a
// maskless bake of the same stamp.
TEST(TerrainRegionBake, StampMaskHotReloadEvictionRebakes)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const GUID maskGuid = GUID::Generate();

    const TerrainHandle handleA = CreateBakedTerrain(svc);
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handleA);
    CreateStampModifier(world, 30.0f, 40.0f, maskGuid);

    TerrainModifierSystem system;
    system.SeedDecodedStampMaskForTests(maskGuid, MakeGradientMask(16, 16), 16, 16);
    system.Update(world, 1.0f / 60.0f); // initial masked bake
    const uint64 versionAfterMaskedBake = dataA->HeightfieldVersion;

    // Idle tick: nothing changed, no bake.
    system.Update(world, 1.0f / 60.0f);
    ASSERT_EQ(dataA->HeightfieldVersion, versionAfterMaskedBake);

    // Simulate the watcher-thread reload event, then tick: drain → evict →
    // forced gather → content-version bump → re-bake (flat white decode).
    svc.EnqueueAssetInvalidation(maskGuid);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_GT(dataA->HeightfieldVersion, versionAfterMaskedBake)
        << "evicting a referenced mask must re-bake";

    // Reference: a maskless stamp bake of the same state.
    const TerrainHandle handleB = CreateBakedTerrain(svc);
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);
    ECS::World worldB;
    CreateTerrainEntity(worldB, handleB);
    CreateStampModifier(worldB, 30.0f, 40.0f, GUID{});
    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)));
}

namespace
{

// The parameters of the first stamp effect in `stack`, or null.
const ModifierStampParams* FirstStamp(const ModifierStack& stack)
{
    for (const ResolvedModifier& mod : stack.AppliedModifiers)
        for (const ResolvedEffect& effect : mod.Effects)
            if (effect.EffectKind == ResolvedEffect::Kind::Stamp)
                return &effect.Stamp;
    return nullptr;
}

} // namespace

// A stamp mask reloads while a job holds the gathered stack. The job reads the mask it took; the new content,
// of the same size, reaches only the next gather.
TEST(TerrainRegionBake, MaskReloadDuringJobKeepsTheJobsCopy)
{
    constexpr uint32 kSide = 24;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID maskGuid = GUID::Generate();
    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, CreateBakedTerrain(svc));
    CreateStampModifier(world, 30.0f, 40.0f, maskGuid);
    TerrainModifierSystem system;
    const std::vector<float32> taken = MakeGradientMask(kSide, kSide);
    system.SeedDecodedStampMaskForTests(maskGuid, taken, kSide, kSide);
    system.Update(world, 1.0f / 60.0f);
    ModifierBakeInputs held;
    TerrainModifierSystemTestAccess::FillBakeInputsWithTheStack(system, held);
    const ModifierStampParams* stamp = FirstStamp(*held.Stack);
    ASSERT_NE(stamp, nullptr);
    ASSERT_NE(stamp->MaskTexels, nullptr);

    // The watcher's event evicts the decoded mask, then the new content decodes.
    svc.EnqueueAssetInvalidation(maskGuid);
    system.Update(world, 1.0f / 60.0f);
    ModifierBakeInputs evicted;
    TerrainModifierSystemTestAccess::FillBakeInputsWithTheStack(system, evicted);
    const ModifierStampParams* evictedStamp = FirstStamp(*evicted.Stack);
    ASSERT_NE(evictedStamp, nullptr);
    ASSERT_NE(evictedStamp->MaskVersion, stamp->MaskVersion) << "the event evicted no mask";
    system.SeedDecodedStampMaskForTests(maskGuid, std::vector<float32>(taken.size(), 0.5f), kSide, kSide);
    ModifierBakeInputs next;
    TerrainModifierSystemTestAccess::FillBakeInputsWithTheStack(system, next);
    ASSERT_NE(next.Stack, held.Stack) << "the reload made no gather: the check below is void";

    EXPECT_EQ(std::vector<float32>(stamp->MaskTexels, stamp->MaskTexels + taken.size()), taken)
        << "a reload changed the mask that a held stack points at";
}

// While a job holds its inputs, the mask is evicted, the stamp and the terrain are destroyed and the system goes.
// Then the job reads the mask its stack points at and finds what it took.
TEST(TerrainRegionBake, DestroyWithBakeInFlightIsClean)
{
    constexpr uint32 kSide = 24;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID maskGuid = GUID::Generate();
    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle terrain = CreateBakedTerrain(svc);
    const ECS::EntityHandle terrainEntity = CreateTerrainEntity(world, terrain);
    const ECS::EntityHandle stampEntity = CreateStampModifier(world, 30.0f, 40.0f, maskGuid);
    auto system = std::make_unique<TerrainModifierSystem>();
    const std::vector<float32> taken = MakeGradientMask(kSide, kSide);
    system->SeedDecodedStampMaskForTests(maskGuid, taken, kSide, kSide);
    system->Update(world, 1.0f / 60.0f);
    auto held = std::make_shared<ModifierBakeInputs>();
    TerrainModifierSystemTestAccess::FillBakeInputsWithTheStack(*system, *held);
    ASSERT_NE(FirstStamp(*held->Stack), nullptr);

    std::promise<void> released;
    std::vector<float32> read;
    JobSystem::WorkStealingThreadPool pool(1);
    JobSystem::TaskHandle job = pool.Submit([held, &read, count = taken.size(), go = released.get_future().share()] {
        go.wait();
        const ModifierStampParams* stamp = FirstStamp(*held->Stack);
        read.assign(stamp->MaskTexels, stamp->MaskTexels + count);
    });
    svc.EnqueueAssetInvalidation(maskGuid);
    system->Update(world, 1.0f / 60.0f);
    world.DestroyEntity(stampEntity);
    world.DestroyEntity(terrainEntity);
    svc.DestroyTerrain(terrain);
    system->Update(world, 1.0f / 60.0f);
    system.reset();
    released.set_value();
    job.Wait();
    EXPECT_EQ(read, taken) << "the job read a mask that the main thread freed";
}

// Heightmap base source (E3, design §9.2 + §3.1): region re-bakes over a
// heightmap-based terrain must reproduce a fresh full bake bit-exactly, and
// the base must actually come from the decoded heightmap.
TEST(TerrainRegionBake, HeightmapBaseRegionBakeMatchesFullBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    // Decoded source at a different resolution than the terrain (33 vs 129)
    // so the bilinear resample path is exercised.
    const GUID heightmapGuid = GUID::Generate();
    Terrain::HeightfieldData source(33, 33);
    source.FillWithNoise(3.0f, 1.0f, 4, 99);
    svc.SeedDecodedHeightmapForTests(heightmapGuid, source);

    const TerrainHandle handleA = CreateBakedTerrainWithBase(
        svc, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);

    // Base sampled from the heightmap: check a sample far from the modifier.
    const float32 inv = 1.0f / static_cast<float32>(kHeightmapDim - 1);
    EXPECT_FLOAT_EQ(dataA->Heightfield.GetSample(2, 2),
                    source.SampleBilinear(2.0f * inv, 2.0f * inv));

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTerrainEntity(worldA, handleA, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    auto modA = CreateFlattenModifier(worldA, 30.0f, 40.0f, 20.0f);

    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f); // initial bake (full: no baseline yet)
    const uint64 hfCursor = SimulateExtractionConsumed(*dataA);

    auto* xf = worldA.GetComponentForWrite<Components::WorldTransform>(modA);
    ASSERT_NE(xf, nullptr);
    xf->Position.X = -20.0f;
    xf->Position.Z = -35.0f;
    systemA.Update(worldA, 1.0f / 60.0f);

    // Region-scoped second bake.
    DirtyRegionLog::Region hfRegion;
    ASSERT_TRUE(dataA->HeightfieldDirtyLog.CollectSince(hfCursor, hfRegion));
    EXPECT_GT(hfRegion.MinX, 0);
    EXPECT_GT(hfRegion.MinZ, 0);
    EXPECT_LT(hfRegion.MaxX, static_cast<int32>(kHeightmapDim));
    EXPECT_LT(hfRegion.MaxZ, static_cast<int32>(kHeightmapDim));

    // Fresh full bake of the final state over the same source.
    const TerrainHandle handleB = CreateBakedTerrainWithBase(
        svc, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);

    ECS::World worldB;
    CreateTerrainEntity(worldB, handleB, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    CreateFlattenModifier(worldB, -20.0f, -35.0f, 20.0f);

    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)));
    ASSERT_EQ(dataA->Splatmap.size(), dataB->Splatmap.size());
    ASSERT_FALSE(dataA->Splatmap.empty());
    EXPECT_EQ(0, std::memcmp(dataA->Splatmap.data(), dataB->Splatmap.data(),
                             dataA->Splatmap.size()));
}

// Flat base source: same parity contract, base is constant zero.
TEST(TerrainRegionBake, FlatBaseRegionBakeMatchesFullBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handleA = CreateBakedTerrainWithBase(
        svc, Components::TerrainBaseSource::Flat, GUID{});
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);
    EXPECT_EQ(dataA->Heightfield.GetSample(2, 2), 0.0f);

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTerrainEntity(worldA, handleA, Components::TerrainBaseSource::Flat);
    auto modA = CreateFlattenModifier(worldA, 30.0f, 40.0f, 20.0f);

    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f);

    auto* xf = worldA.GetComponentForWrite<Components::WorldTransform>(modA);
    ASSERT_NE(xf, nullptr);
    xf->Position.X = -20.0f;
    xf->Position.Z = -35.0f;
    systemA.Update(worldA, 1.0f / 60.0f);

    const TerrainHandle handleB = CreateBakedTerrainWithBase(
        svc, Components::TerrainBaseSource::Flat, GUID{});
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);

    ECS::World worldB;
    CreateTerrainEntity(worldB, handleB, Components::TerrainBaseSource::Flat);
    CreateFlattenModifier(worldB, -20.0f, -35.0f, 20.0f);

    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)));
    ASSERT_EQ(dataA->Splatmap.size(), dataB->Splatmap.size());
    EXPECT_EQ(0, std::memcmp(dataA->Splatmap.data(), dataB->Splatmap.data(),
                             dataA->Splatmap.size()));
}

// Work quiescence (#405 pattern) for heightmap-based terrains: the base
// source folds into the terrain-state hash (GUID + content version), which
// must NOT self-trigger — idle ticks after the first bake do zero bake work.
TEST(TerrainRegionBake, HeightmapIdleTerrainDoesNotRebake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const GUID heightmapGuid = GUID::Generate();
    Terrain::HeightfieldData source(33, 33);
    source.FillWithNoise(3.0f, 1.0f, 4, 99);
    svc.SeedDecodedHeightmapForTests(heightmapGuid, source);

    const TerrainHandle handle = CreateBakedTerrainWithBase(
        svc, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    auto* data = svc.GetTerrainData(handle);
    ASSERT_NE(data, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handle, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    CreateFlattenModifier(world, 30.0f, 40.0f, 20.0f);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // initial bake applies the modifier
    const uint64 versionAfterFirstBake = data->HeightfieldVersion;
    const uint64 hfCursor = SimulateExtractionConsumed(*data);
    ASSERT_GT(versionAfterFirstBake, 0u);

    for (int i = 0; i < 3; ++i)
        system.Update(world, 1.0f / 60.0f);

    EXPECT_EQ(data->HeightfieldVersion, versionAfterFirstBake);
    DirtyRegionLog::Region hfRegion;
    EXPECT_FALSE(data->HeightfieldDirtyLog.CollectSince(hfCursor, hfRegion));
    EXPECT_FALSE(data->SplatmapDirty);
}

// Heightmap content eviction with modifiers present: the reload lane must
// force a full re-bake, and the re-decode failure (no AssetManager in tests)
// must land on the documented flat fallback — matching a fresh full bake
// over an unresolvable heightmap source.
TEST(TerrainRegionBake, HeightmapEvictionRebakesModifiedTerrain)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const GUID heightmapGuid = GUID::Generate();
    Terrain::HeightfieldData source(33, 33);
    source.FillWithNoise(3.0f, 1.0f, 4, 99);
    svc.SeedDecodedHeightmapForTests(heightmapGuid, source);

    const TerrainHandle handleA = CreateBakedTerrainWithBase(
        svc, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    auto* dataA = svc.GetTerrainData(handleA);
    ASSERT_NE(dataA, nullptr);

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTerrainEntity(worldA, handleA, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    CreateFlattenModifier(worldA, 30.0f, 40.0f, 20.0f);

    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f); // initial heightmap-based bake
    const uint64 versionAfterFirstBake = dataA->HeightfieldVersion;

    // Idle tick: quiet.
    systemA.Update(worldA, 1.0f / 60.0f);
    ASSERT_EQ(dataA->HeightfieldVersion, versionAfterFirstBake);

    // Watcher-thread reload event → drain → evict → full re-bake. The
    // re-decode fails without an AssetManager, so the base falls back flat.
    svc.EnqueueAssetInvalidation(heightmapGuid);
    systemA.Update(worldA, 1.0f / 60.0f);
    EXPECT_GT(dataA->HeightfieldVersion, versionAfterFirstBake)
        << "evicting a referenced heightmap must re-bake";

    // Reference: fresh full bake with an unresolvable heightmap source.
    const GUID missingGuid = GUID::Generate();
    const TerrainHandle handleB = CreateBakedTerrainWithBase(
        svc, Components::TerrainBaseSource::HeightmapAsset, missingGuid);
    auto* dataB = svc.GetTerrainData(handleB);
    ASSERT_NE(dataB, nullptr);

    ECS::World worldB;
    CreateTerrainEntity(worldB, handleB, Components::TerrainBaseSource::HeightmapAsset, missingGuid);
    CreateFlattenModifier(worldB, 30.0f, 40.0f, 20.0f);

    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)));
    ASSERT_EQ(dataA->Splatmap.size(), dataB->Splatmap.size());
    EXPECT_EQ(0, std::memcmp(dataA->Splatmap.data(), dataB->Splatmap.data(),
                             dataA->Splatmap.size()));
}

// Modifier-free heightmap terrain (the natural authoring state for pure
// imports) must be completely idle: no bake work on any tick after creation.
TEST(TerrainRegionBake, ModifierFreeHeightmapIdleDoesNotRebake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const GUID heightmapGuid = GUID::Generate();
    Terrain::HeightfieldData source(33, 33);
    source.FillWithNoise(3.0f, 1.0f, 4, 99);
    svc.SeedDecodedHeightmapForTests(heightmapGuid, source);

    const TerrainHandle handle = CreateBakedTerrainWithBase(
        svc, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    auto* data = svc.GetTerrainData(handle);
    ASSERT_NE(data, nullptr);
    const uint64 versionAfterCreation = data->HeightfieldVersion;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handle, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);

    TerrainModifierSystem system;
    for (int i = 0; i < 4; ++i)
        system.Update(world, 1.0f / 60.0f);

    EXPECT_EQ(data->HeightfieldVersion, versionAfterCreation)
        << "idle modifier-free heightmap terrain must never re-bake";
}

// A heightmap content eviction must re-fill a MODIFIER-FREE terrain too: the
// empty-modifier hash sentinel can't see it, so the base-input baseline is
// the trigger — and post-bake it must go quiet again (#405 discipline).
TEST(TerrainRegionBake, ModifierFreeHeightmapEvictionRefillsBase)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const GUID heightmapGuid = GUID::Generate();
    Terrain::HeightfieldData source(33, 33);
    source.FillWithNoise(3.0f, 1.0f, 4, 99);
    svc.SeedDecodedHeightmapForTests(heightmapGuid, source);

    const TerrainHandle handle = CreateBakedTerrainWithBase(
        svc, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    auto* data = svc.GetTerrainData(handle);
    ASSERT_NE(data, nullptr);
    const uint64 versionAfterCreation = data->HeightfieldVersion;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handle, Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // seeds the base-input baseline, no bake
    ASSERT_EQ(data->HeightfieldVersion, versionAfterCreation);
    const float32 inv = 1.0f / static_cast<float32>(kHeightmapDim - 1);
    ASSERT_FLOAT_EQ(data->Heightfield.GetSample(2, 2),
                    source.SampleBilinear(2.0f * inv, 2.0f * inv));

    // Watcher-thread reload event → drain → evict → base-only re-fill. The
    // re-decode fails without an AssetManager, so the base lands flat.
    svc.EnqueueAssetInvalidation(heightmapGuid);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_GT(data->HeightfieldVersion, versionAfterCreation)
        << "heightmap eviction must re-fill even with zero modifiers";
    EXPECT_EQ(data->Heightfield.GetSample(2, 2), 0.0f);
    EXPECT_EQ(data->Heightfield.GetSample(kHeightmapDim / 2, kHeightmapDim / 2), 0.0f);

    // Post-refill quiescence: the baseline re-seeds with the bake.
    const uint64 versionAfterRefill = data->HeightfieldVersion;
    for (int i = 0; i < 3; ++i)
        system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(data->HeightfieldVersion, versionAfterRefill);
}

// ============================================================================
// E6: tiled terrain region bake
// ============================================================================

namespace
{
// A tiled terrain `tilesX` * `tileWorld` meters wide and `tileWorld` deep. A tile has at most 1025 x 1025 samples, so
// the default is `tilesX` by one tile at 1 sample a meter and 2 * `tilesX` by two at 2. Each tile loads the Generated
// noise base and is set to LodState Full, because the modifier bake changes only Full tiles.
constexpr float32 kTiledTileWorld = 1024.0f;
constexpr float32 kTiledHeightScale = 64.0f;

// Loads every tile of `handle` and sets it to LodState Full.
void LoadEveryTileFull(TerrainService& svc, TiledTerrainHandle handle)
{
    const TiledTerrainConfig& config = svc.GetTiledTerrainData(handle)->Config;
    for (uint32 z = 0; z < config.TilesPerAxisZ; ++z)
        for (uint32 x = 0; x < config.TilesPerAxisX; ++x)
            svc.LoadTile(handle, TileCoord{static_cast<int32>(x), static_cast<int32>(z)})->LodState =
                TileLodState::Full;
}

TiledTerrainHandle CreateResidentTiledTerrain(TerrainService& svc, uint32 tilesX, float32 samplesPerMeter = 1.0f,
                                              float32 originX = 0.0f, float32 originZ = 0.0f,
                                              float32 tileWorld = kTiledTileWorld)
{
    TiledTerrainConfig cfg{};
    cfg.Base = TerrainTests::GeneratedNoiseBase();
    cfg.WorldSizeX = static_cast<float32>(tilesX) * tileWorld;
    cfg.WorldSizeZ = tileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = samplesPerMeter;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    TerrainTests::PlaceTiledTerrainCorner(*svc.GetTiledTerrainData(handle), originX, originZ);
    LoadEveryTileFull(svc, handle);
    return handle;
}

// The component's values of a terrain that no edit reached, which a streaming update reads: the height scale is the
// set's value at its creation.
TileComposeTerrainValues UneditedTerrainValues(const TiledTerrainData& tiled)
{
    return TileComposeTerrainValues{.HeightScale = tiled.Config.HeightScale, .WorldOriginY = 0.0f};
}

ECS::EntityHandle CreateTiledTerrainEntity(ECS::World& world, TiledTerrainHandle handle, uint32 tilesX,
                                           float32 tileWorld = kTiledTileWorld)
{
    auto e = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = static_cast<float32>(tilesX) * tileWorld;
    terrain.SizeZ = tileWorld;
    terrain.HeightScale = kTiledHeightScale;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    world.AddComponentImmediate<Components::Terrain>(e, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(
        e, TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain));
    return e;
}

TerrainTileData* Tile(TiledTerrainData* tiled, int32 x, int32 z)
{
    return tiled->Tiles.at(TileCoord{x, z}).get();
}

// Square NxN resident tiled terrain (the timing harness models the editor's 2048m/spm2
// case = 4x4 tiles of 1025^2). All tiles Full-resident from the start.
TiledTerrainHandle CreateResidentSquareTiledTerrain(TerrainService& svc, uint32 tilesPerAxis)
{
    TiledTerrainConfig cfg{};
    cfg.Base = TerrainTests::GeneratedNoiseBase();
    cfg.WorldSizeX = static_cast<float32>(tilesPerAxis) * kTiledTileWorld;
    cfg.WorldSizeZ = static_cast<float32>(tilesPerAxis) * kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    LoadEveryTileFull(svc, handle);
    return handle;
}

ECS::EntityHandle CreateSquareTiledTerrainEntity(ECS::World& world, TiledTerrainHandle handle,
                                                 uint32 tilesPerAxis)
{
    auto e = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = static_cast<float32>(tilesPerAxis) * kTiledTileWorld;
    terrain.SizeZ = static_cast<float32>(tilesPerAxis) * kTiledTileWorld;
    terrain.HeightScale = kTiledHeightScale;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    world.AddComponentImmediate<Components::Terrain>(e, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(
        e, TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain));
    return e;
}
} // namespace

// TIMING HARNESS (DISABLED — run with --gtest_also_run_disabled_tests). Not an
// assertion: measures the per-dab modifier-system CPU cost on a 16-tile (4x4 x 1025^2)
// terrain (the editor's 2048m/spm2 case), the per-dab primitive costs, and the CPU
// normal regen of a whole tile against a dab region. GPU upload is not measured.
TEST(TerrainRegionBake, DISABLED_SculptStrokeTiming)
{
    using Clock = std::chrono::steady_clock;
    auto& prof = GameEngine::Profiling::CpuProfiler::Get();
    prof.SetEnabled(true);

    // GE_TERRAIN_HARNESS_AXIS: 4 = editor 2048m/spm2 (16 tiles); 8 = 4096m (64 tiles).
    uint32 axis = 4;
    if (const char* a = std::getenv("GE_TERRAIN_HARNESS_AXIS"))
    {
        const long v = std::strtol(a, nullptr, 10);
        if (v >= 1 && v <= 16) axis = static_cast<uint32>(v);
    }

    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentSquareTiledTerrain(svc, axis);
    auto* tiled = svc.GetTiledTerrainData(handle);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateSquareTiledTerrainEntity(world, handle, axis);
    auto mod = CreateFlattenModifier(world, 200.0f, 200.0f, 300.0f); // raise well above the band
    TerrainModifierSystem system;

    prof.BeginFrame();
    system.Update(world, 1.0f / 60.0f); // full bake (warm)

    // Scripted raise stroke: sweep the flatten across tiles AND grow its target each dab so
    // the global height max climbs, as a real raise brush accumulates height.
    constexpr int kDabs = 24;
    double dabMsMax = 0.0, dabMsSum = 0.0;
    for (int d = 0; d < kDabs; ++d)
    {
        auto* xf = world.GetComponentForWrite<Components::WorldTransform>(mod);
        xf->Position.X = 200.0f + static_cast<float32>(d) * 60.0f; // sweep across X (crosses tiles)
        xf->Position.Z = 200.0f + static_cast<float32>(d % 4) * 40.0f;
        auto* fm = world.GetComponentForWrite<Components::TerrainFlattenEffect>(mod);
        fm->TargetHeight = 120.0f + static_cast<float32>(d) * 16.0f; // climbs the global max each dab
        prof.BeginFrame();
        const auto t0 = Clock::now();
        system.Update(world, 1.0f / 60.0f);
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        dabMsSum += ms;
        dabMsMax = std::max(dabMsMax, ms);
    }

    std::printf("\n[SculptStrokeTiming] tiles=%ux%u  res=1025\n", axis, axis);
    std::printf("  per-dab (modifier CPU only, excludes GPU upload): avg %.3f ms  worst %.3f ms  "
                "over %d dabs\n", dabMsSum / kDabs, dabMsMax, kDabs);

    // Per-dab COST ATTRIBUTION. The engine-side GE_CPU_PROFILE scopes record to a
    // different CpuProfiler instance than a unit test can enable (header-only
    // singleton duplicated across the static-lib boundary), so attribute the
    // per-dab cost by micro-benching the same primitives the region bake runs on
    // one 1025^2 tile: the full-tile min/max rescan (RefreshTileHeightRange, run
    // once per touched tile), a dab-sized region noise refill, a dab-sized region
    // splat regen, and the region-vs-whole normal regen. A dab that crosses N
    // tiles pays roughly N x (min/max + region-noise + region-splat + region-normal).
    auto* t = Tile(tiled, 0, 0);
    const uint32 tw = t->Heightfield().GetWidth(), th = t->Heightfield().GetHeight();
    constexpr int reps = 8;

    // Full-tile min/max scan (the RefreshTileHeightRange shape).
    auto tm0 = Clock::now();
    volatile float32 sink = 0.0f;
    for (int r = 0; r < reps; ++r)
    {
        float32 mn = 1e30f, mx = -1e30f;
        for (uint32 z = 0; z < th; ++z)
            for (uint32 x = 0; x < tw; ++x)
            {
                const float32 s = t->Heightfield().GetSample(x, z);
                mn = std::min(mn, s); mx = std::max(mx, s);
            }
        sink = mn + mx;
    }
    const double minmaxMs = std::chrono::duration<double, std::milli>(Clock::now() - tm0).count() / reps;

    // Dab-sized region noise refill (48x48).
    auto tn0 = Clock::now();
    for (int r = 0; r < reps; ++r)
        t->WritableHeightfield().FillRegionWithNoiseWorldSpace(Terrain::TerrainNoiseStack{}, 0.0f, 0.0f,
                                                               tiled->Corner().Float32X(), tiled->Corner().Float32Z(),
                                                     1024.0f, 1024.0f, 500, 500, 548, 548, 0.0f);
    const double regionNoiseMs = std::chrono::duration<double, std::milli>(Clock::now() - tn0).count() / reps;

    // Dab-sized region splat RESET (48x48). This is the clear only — the rule
    // evaluation that now places the material is not measured here, so this number
    // is a floor on the splat cost of a dab, not the cost.
    auto ts0 = Clock::now();
    for (int r = 0; r < reps; ++r)
        ResetSplatmapRegion(t->Heightfield(), t->Splatmap, 500, 500, 548, 548);
    const double regionSplatMs = std::chrono::duration<double, std::milli>(Clock::now() - ts0).count() / reps;

    std::printf("  PER-DAB PRIMITIVE COSTS (one 1025^2 tile, %s runtime):\n",
#ifdef NDEBUG
                "release"
#else
                "debug/debugfast"
#endif
    );
    std::printf("      full-tile min/max rescan (per touched tile): %.4f ms\n", minmaxMs);
    std::printf("      region noise refill (48x48 dab):             %.4f ms\n", regionNoiseMs);
    std::printf("      region splat reset  (48x48 dab, clear only): %.4f ms\n", regionSplatMs);
    (void)sink;

    // Whole-tile vs region normal regen on one 1025^2 tile.
    std::vector<uint8> nm;
    uint32 nw = 0, nh = 0;
    auto tw0 = Clock::now();
    for (int r = 0; r < reps; ++r)
        GenerateNormalmapFromHeightfield(t->Heightfield(), 1024.0f, 1024.0f, kTiledHeightScale, nm, nw, nh);
    const double wholeMs = std::chrono::duration<double, std::milli>(Clock::now() - tw0).count() / reps;
    auto tr0 = Clock::now();
    for (int r = 0; r < reps; ++r)
        GenerateNormalmapRegionFromHeightfield(t->Heightfield(), 1024.0f, 1024.0f, kTiledHeightScale, nm,
                                               500, 500, 548, 548); // ~48x48 dab patch
    const double regionMs = std::chrono::duration<double, std::milli>(Clock::now() - tr0).count() / reps;
    std::printf("  normal regen (1025^2 tile): whole %.3f ms vs 48x48 region %.4f ms (%.0fx)\n\n",
                wholeMs, regionMs, wholeMs / std::max(regionMs, 1e-6));

    prof.SetEnabled(false);
}

// PLANAR GPU-BAKE DRAG TIMING (DISABLED — run with --gtest_also_run_disabled_tests). The #602
// flatten-drag before/after: a radius-100 flatten dragged across a spm2 512m-tile planar terrain,
// timing the per-drag-tick MODIFIER-SYSTEM CPU cost on a terrain that is not eligible for the GPU bake
// (the per-tile CPU region bake — base-noise refill + splat regen + region normal + block min/max on
// every tile the footprint straddles) vs an eligible one (record the straddled tiles into the batch +
// return; height/normal/splat are produced on the GPU). Asserts only the path of each sweep — prints
// min/avg/worst per-tick ms for both paths so the ~6-14 ms CPU tick is shown collapsing to a sub-2 ms
// record-and-dispatch tick. Effect-side, min-of-N over the sweep. GE_TERRAIN_HARNESS_WORLD picks the terrain extent
// (default 2048 m = 4x4 tiles; 4096 = 8x8, the 4096 m, 64-tile configuration).
TEST(TerrainRegionBake, DISABLED_PlanarGpuBakeDragTiming)
{
    using Clock = std::chrono::steady_clock;

    float32 worldSize = 2048.0f;
    if (const char* a = std::getenv("GE_TERRAIN_HARNESS_WORLD"))
    {
        const double v = std::strtod(a, nullptr);
        if (v >= 1024.0 && v <= 8192.0) worldSize = static_cast<float32>(v);
    }

    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    TiledTerrainConfig cfg{};
    cfg.Base = TerrainTests::GeneratedNoiseBase(); // the GPU bake composes only this base
    cfg.WorldSizeX = worldSize;
    cfg.WorldSizeZ = worldSize;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 2.0f; // #602 spm2 -> 512 m / 1025-res tiles
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    const uint32 tilesX = tiled->Config.TilesPerAxisX;
    const uint32 tilesZ = tiled->Config.TilesPerAxisZ;
    for (uint32 z = 0; z < tilesZ; ++z)
        for (uint32 x = 0; x < tilesX; ++x)
            svc.LoadTile(handle, TileCoord{static_cast<int32>(x), static_cast<int32>(z)})->LodState =
                TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    auto e = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = worldSize;
    terrain.SizeZ = worldSize;
    terrain.HeightScale = kTiledHeightScale;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    world.AddComponentImmediate<Components::Terrain>(e, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(
        e, TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain));
    auto mod = CreateFlattenModifier(world, 512.0f, 512.0f, 60.0f); // on a 512 m tile seam
    world.GetComponentForWrite<Components::TerrainModifierVolume>(mod)->Radius = 100.0f; // #602 footprint

    TerrainModifierSystem system;

    // Drag sweep: creep the flatten in 10 m steps along a tile seam so each tick's old-union-new
    // rect straddles 2-4 tiles (the #602 fan-out). The GPU cost is independent of the height state,
    // so running the CPU sweep first (which mutates heights) then the GPU sweep on the same terrain
    // is a fair A/B. Returns {min, avg, worst} per-tick ms.
    auto runSweep = [&](bool gpu) {
        tiled->AtlasGpuBakeEligible = gpu; // a terrain that extraction does not mark bakes on the CPU
        world.GetComponentForWrite<Components::WorldTransform>(mod)->Position.X = 512.0f;
        world.GetComponentForWrite<Components::WorldTransform>(mod)->Position.Z = 512.0f;
        system.Update(world, 1.0f / 60.0f); // warm: settle onto the start position
        constexpr int kTicks = 20;
        double mn = 1e30, sum = 0.0, mx = 0.0;
        for (int d = 0; d < kTicks; ++d)
        {
            auto* xf = world.GetComponentForWrite<Components::WorldTransform>(mod);
            xf->Position.X = 512.0f + static_cast<float32>(d + 1) * 10.0f; // creep across the seam
            xf->Position.Z = 512.0f + static_cast<float32>((d % 5) * 6);   // wiggle -> continuous drag
            const auto t0 = Clock::now();
            system.Update(world, 1.0f / 60.0f);
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            mn = std::min(mn, ms);
            sum += ms;
            mx = std::max(mx, ms);
        }
        EXPECT_EQ(tiled->HeightBakeReport.Path, gpu ? TerrainHeightBakePath::Gpu : TerrainHeightBakePath::Cpu);
        return std::array<double, 3>{mn, sum / kTicks, mx};
    };

    const std::array<double, 3> cpu = runSweep(false);
    const std::array<double, 3> gpu = runSweep(true);

    std::printf("\n[PlanarGpuBakeDragTiming] world=%.0fm  tiles=%ux%u  res=1025  radius=100  %s\n",
                worldSize, tilesX, tilesZ,
#ifdef NDEBUG
                "release");
#else
                "debug/debugfast");
#endif
    std::printf("  CPU path (terrain not eligible):     per-tick  min %.3f  avg %.3f  worst %.3f ms\n",
                cpu[0], cpu[1], cpu[2]);
    std::printf("  GPU path (eval-skip record+return):  per-tick  min %.3f  avg %.3f  worst %.3f ms\n",
                gpu[0], gpu[1], gpu[2]);
    std::printf("  speedup (avg): %.1fx   (min-of-N CPU %.3f -> GPU %.3f ms)\n\n",
                cpu[1] / std::max(gpu[1], 1e-6), cpu[0], gpu[0]);
}

// TILED MODIFIER BAKE ATTRIBUTION (DISABLED — run with --gtest_also_run_disabled_tests).
// Reproduces a hitch (a LARGE-radius flatten modifier nudged
// across a tiled terrain) and splits the per-nudge cost into (1) the modifier-system
// CPU bake and (2) the extraction-thread normal regen, replicating the EXACT whole-vs-
// region decision patchSlot makes (TerrainExtractionSystem.cpp) so the ~184 ms editor
// number can be attributed without a GPU. The existing SculptStrokeTiming harness uses
// a radius-25 modifier (CreateFlattenModifier hardcodes it), whose old∪new dirty rect
// is small — it does NOT surface the large-radius modifier fan-out this measures.
//   GE_TERRAIN_HARNESS_AXIS: tiles per axis (default 4). GE_TERRAIN_MOD_RADIUS: flatten
//   radius in world units (default 200). GE_TERRAIN_MOD_NUDGE: per-step move (default 50).
TEST(TerrainRegionBake, DISABLED_TiledModifierBakeAttribution)
{
    using Clock = std::chrono::steady_clock;

    uint32 axis = 4;
    if (const char* a = std::getenv("GE_TERRAIN_HARNESS_AXIS"))
    {
        const long v = std::strtol(a, nullptr, 10);
        if (v >= 1 && v <= 16) axis = static_cast<uint32>(v);
    }
    float32 radius = 200.0f;
    if (const char* r = std::getenv("GE_TERRAIN_MOD_RADIUS"))
        radius = static_cast<float32>(std::atof(r));
    float32 nudge = 50.0f;
    if (const char* n = std::getenv("GE_TERRAIN_MOD_NUDGE"))
        nudge = static_cast<float32>(std::atof(n));

    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentSquareTiledTerrain(svc, axis);
    auto* tiled = svc.GetTiledTerrainData(handle);

    ECS::World world;
    // A pool lets the modifier bake fan its per-tile row bands across workers.
    JobSystem::WorkStealingThreadPool pool(std::max(2u, std::thread::hardware_concurrency()));
    world.SetJobSystem(&pool);
    RegisterModifierLifecycleEvents(world);
    CreateSquareTiledTerrainEntity(world, handle, axis);

    // Large-radius flatten centered on the terrain, nudged along X (one burst).
    const float32 terrainWorld = static_cast<float32>(axis) * kTiledTileWorld;
    const float32 startX = terrainWorld * 0.5f - static_cast<float32>(3) * nudge; // start left-of-center
    const float32 centerZ = terrainWorld * 0.5f;
    auto modEntity = world.CreateEntity();
    {
        Components::TerrainModifierVolume vol{};
        vol.Shape = Components::TerrainVolumeShape::Circle;
        vol.Radius = radius;
        vol.Falloff = 16.0f;
        world.AddComponentImmediate<Components::TerrainModifierVolume>(modEntity, vol);

        Components::TerrainFlattenEffect fx{};
        fx.UseVolumeHeight = false;
        fx.TargetHeight = 60.0f;
        world.AddComponentImmediate<Components::TerrainFlattenEffect>(modEntity, fx);
        Components::WorldTransform xf{};
        xf.Position.X = startX;
        xf.Position.Z = centerZ;
        world.AddComponentImmediate<Components::WorldTransform>(modEntity, xf);
    }

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // full bake (warm)

    // Seed each resident tile's persistent normal (the extraction cook does this once)
    // so the region fast-path is eligible on the first nudge, matching the editor after
    // the terrain has rendered a frame. NormalmapVersion := HeightfieldVersion (current).
    const uint32 res = Tile(tiled, 0, 0)->Heightfield().GetWidth();
    for (auto& [coord, tp] : tiled->Tiles)
    {
        if (!tp || tp->LodState != TileLodState::Full) continue;
        uint32 nw = 0, nh = 0;
        GenerateNormalmapFromHeightfield(tp->Heightfield(), kTiledTileWorld, kTiledTileWorld,
                                         kTiledHeightScale, tp->Normalmap, nw, nh);
        tp->NormalmapWidth = nw;
        tp->NormalmapHeight = nh;
        tp->NormalmapVersion = tp->HeightfieldVersion;
        tp->ClearDirty();
        tp->SplatmapDirty = false;
    }

    // Replicate patchSlot's whole-vs-region decision + time the normal regen it drives.
    // Returns the extraction CPU ms and fills the path counters. Mirrors
    // TerrainExtractionSystem.cpp:1177-1199 (region gate) + 1252 (whole) / 1109 (region).
    constexpr int32 kEditRegionPad = 2;
    auto extractionCostThisFrame = [&](int32& outWholeTiles, int32& outRegionTiles,
                                       double& outNormalMs, uint64& outUploadBytes) {
        outWholeTiles = 0; outRegionTiles = 0; outNormalMs = 0.0; outUploadBytes = 0;
        const int32 last = static_cast<int32>(res) - 1;
        std::vector<uint8> nmScratch;
        for (auto& [coord, tp] : tiled->Tiles)
        {
            if (!tp || tp->LodState != TileLodState::Full) continue;
            if (!tp->HeightfieldDirty) continue;
            const bool normalSeeded = tp->Normalmap.size() ==
                                          static_cast<size_t>(res) * res * 4u &&
                                      tp->NormalmapWidth == res && tp->NormalmapHeight == res;
            const bool splatNative = tp->Splatmap.size() ==
                                         static_cast<size_t>(res) * res * 4u &&
                                     tp->SplatmapWidth == res && tp->SplatmapHeight == res;
            bool tookRegion = false;
            int32 rx0 = 0, rz0 = 0, rx1 = last, rz1 = last;
            if (normalSeeded && splatNative && tp->HeightfieldVersion > tp->NormalmapVersion)
            {
                DirtyRegionLog::Region dirty;
                if (tp->HeightfieldDirtyLog.CollectSince(tp->NormalmapVersion, dirty) &&
                    !dirty.IsEmpty())
                {
                    rx0 = std::max(dirty.MinX - kEditRegionPad, 0);
                    rz0 = std::max(dirty.MinZ - kEditRegionPad, 0);
                    rx1 = std::min(dirty.MaxX - 1 + kEditRegionPad, last);
                    rz1 = std::min(dirty.MaxZ - 1 + kEditRegionPad, last);
                    const bool wholeTile = rx0 == 0 && rz0 == 0 && rx1 == last && rz1 == last;
                    tookRegion = !wholeTile;
                }
            }
            const auto t0 = Clock::now();
            if (tookRegion)
            {
                GenerateNormalmapRegionFromHeightfield(tp->Heightfield(), kTiledTileWorld,
                                                       kTiledTileWorld, kTiledHeightScale,
                                                       tp->Normalmap, rx0, rz0, rx1, rz1);
                ++outRegionTiles;
                const uint64 w = static_cast<uint64>(rx1 - rx0 + 1);
                const uint64 h = static_cast<uint64>(rz1 - rz0 + 1);
                outUploadBytes += w * h * 4u * 3u; // height + normal + splat
            }
            else
            {
                uint32 nw = 0, nh = 0;
                GenerateNormalmapFromHeightfield(tp->Heightfield(), kTiledTileWorld, kTiledTileWorld,
                                                 kTiledHeightScale, tp->Normalmap, nw, nh);
                ++outWholeTiles;
                outUploadBytes += static_cast<uint64>(res) * res * 4u * 3u;
            }
            outNormalMs += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            tp->NormalmapVersion = tp->HeightfieldVersion;
            tp->ClearDirty();
            tp->SplatmapDirty = false;
        }
    };

    constexpr int kNudges = 8;
    double bakeMsSum = 0, bakeMsWorst = 0, extractMsSum = 0, extractMsWorst = 0;
    int wholeTilesTotal = 0, regionTilesTotal = 0;
    uint64 uploadBytesTotal = 0;
    for (int i = 0; i < kNudges; ++i)
    {
        auto* xf = world.GetComponentForWrite<Components::WorldTransform>(modEntity);
        xf->Position.X = startX + static_cast<float32>(i + 1) * nudge;

        const auto b0 = Clock::now();
        system.Update(world, 1.0f / 60.0f);
        const double bakeMs = std::chrono::duration<double, std::milli>(Clock::now() - b0).count();
        bakeMsSum += bakeMs; bakeMsWorst = std::max(bakeMsWorst, bakeMs);

        int32 wholeT = 0, regionT = 0; double normalMs = 0; uint64 uploadBytes = 0;
        extractionCostThisFrame(wholeT, regionT, normalMs, uploadBytes);
        extractMsSum += normalMs; extractMsWorst = std::max(extractMsWorst, normalMs);
        wholeTilesTotal += wholeT; regionTilesTotal += regionT; uploadBytesTotal += uploadBytes;
    }

    std::printf("\n[TiledModifierBakeAttribution] tiles=%ux%u res=%u radius=%.0f nudge=%.0f "
                "runtime=%s\n", axis, axis, res, radius, nudge,
#ifdef NDEBUG
                "release"
#else
                "debug/debugfast"
#endif
    );
    std::printf("  MODIFIER CPU BAKE:   avg %.3f ms  worst %.3f ms  (over %d nudges)\n",
                bakeMsSum / kNudges, bakeMsWorst, kNudges);
    std::printf("  EXTRACTION NORMAL:   avg %.3f ms  worst %.3f ms\n",
                extractMsSum / kNudges, extractMsWorst);
    std::printf("  PER-NUDGE FRAME EST: avg %.3f ms  worst %.3f ms  (bake + normal regen)\n",
                (bakeMsSum + extractMsSum) / kNudges, bakeMsWorst + extractMsWorst);
    std::printf("  extraction tiles/nudge: whole-bail %.1f  region %.1f\n",
                static_cast<double>(wholeTilesTotal) / kNudges,
                static_cast<double>(regionTilesTotal) / kNudges);
    std::printf("  upload bytes/nudge: %.2f MB\n\n",
                (static_cast<double>(uploadBytesTotal) / kNudges) / (1024.0 * 1024.0));
}

// Both the initial full bake and a subsequent region edit must match the serial path byte for
// byte. Global normalized-height rules make the splat oracle depend on the completed shared height
// range, and the parallel update runs from a worker to exercise the scheduler's nested join.
TEST(TerrainRegionBake, ParallelTiledModifierBakeMatchesSerial)
{
    constexpr uint32 kAxis = 2;
    auto bake = [&](JobSystem::WorkStealingThreadPool* pool,
                    std::vector<std::vector<float32>>& outHeights,
                    std::vector<std::vector<uint8>>& outSplats, double& fullBakeMs) {
        ScopedTerrainService scoped; // fresh service per run (sequential, not nested)
        auto& svc = TerrainService::Get();
        const auto handle = CreateResidentSquareTiledTerrain(svc, kAxis);
        auto* tiled = svc.GetTiledTerrainData(handle);

        ECS::World world;
        if (pool)
            world.SetJobSystem(pool);
        RegisterModifierLifecycleEvents(world);
        CreateSquareTiledTerrainEntity(world, handle, kAxis);
        CreateGlobalRulesModifier(world);

        const float32 terrainWorld = static_cast<float32>(kAxis) * kTiledTileWorld;
        auto e = world.CreateEntity();
        Components::TerrainModifierVolume vol{};
        vol.Shape = Components::TerrainVolumeShape::Circle;
        vol.Radius = 200.0f; // wide region -> exceeds the parallel-dispatch threshold
        vol.Falloff = 16.0f;
        world.AddComponentImmediate<Components::TerrainModifierVolume>(e, vol);

        Components::TerrainFlattenEffect fx{};
        fx.UseVolumeHeight = false;
        fx.TargetHeight = 80.0f;
        world.AddComponentImmediate<Components::TerrainFlattenEffect>(e, fx);
        Components::WorldTransform xf{};
        xf.Position.X = terrainWorld * 0.5f;
        xf.Position.Z = terrainWorld * 0.5f;
        world.AddComponentImmediate<Components::WorldTransform>(e, xf);

        TerrainModifierSystem system;
        const auto fullStart = std::chrono::steady_clock::now();
        system.Update(world, 1.0f / 60.0f);
        fullBakeMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - fullStart).count();

        std::vector<TileCoord> coords;
        for (auto& [c, tp] : tiled->Tiles)
            coords.push_back(c);
        std::sort(coords.begin(), coords.end());
        const auto snapshot = [&]() {
            for (const auto& c : coords)
            {
                auto* tp = tiled->Tiles.at(c).get();
                outHeights.emplace_back(
                    tp->Heightfield().GetRawSamples(),
                    tp->Heightfield().GetRawSamples() + tp->Heightfield().GetSampleCount());
                outSplats.push_back(tp->Splatmap);
            }
        };
        snapshot(); // initial full bake must already be correct before any region work can repair it
        auto* w = world.GetComponentForWrite<Components::WorldTransform>(e);
        w->Position.X += 60.0f;
        system.Update(world, 1.0f / 60.0f);
        snapshot();
    };

    std::vector<std::vector<float32>> hSerial, hParallel;
    std::vector<std::vector<uint8>> sSerial, sParallel;
    double serialFullMs = 0.0, parallelFullMs = 0.0;
    bake(nullptr, hSerial, sSerial, serialFullMs);
    {
        // Declared before the pool: the job can still be inside set_value() after the wait returns.
        std::promise<void> started;
        JobSystem::WorkStealingThreadPool pool(4);
        JobSystem::JobCounter counter;
        auto workerStarted = started.get_future();
        pool.Run([&]() {
            started.set_value();
            bake(&pool, hParallel, sParallel, parallelFullMs);
        }, counter);
        // Do not let the main thread's helping Wait execute the outer update itself.
        workerStarted.wait();
        pool.Wait(counter);
    }
    std::printf("[FullModifierBake] tiles=%u serial=%.3fms parallel=%.3fms workers=4\n",
                kAxis * kAxis, serialFullMs, parallelFullMs);

    ASSERT_EQ(hSerial.size(), hParallel.size());
    ASSERT_EQ(hSerial.size(), 2u * kAxis * kAxis);
    std::size_t weighted = 0;
    for (size_t i = 0; i < hSerial.size(); ++i)
    {
        ASSERT_EQ(hSerial[i].size(), hParallel[i].size());
        EXPECT_EQ(0, std::memcmp(hSerial[i].data(), hParallel[i].data(),
                                 hSerial[i].size() * sizeof(float32)))
            << "tile index " << i << " heightfield differs (parallel vs serial)";
        ASSERT_EQ(sSerial[i].size(), sParallel[i].size());
        EXPECT_EQ(0, std::memcmp(sSerial[i].data(), sParallel[i].data(), sSerial[i].size()))
            << "tile index " << i << " splatmap differs (parallel vs serial)";
        weighted += WeightedTexelCount(sSerial[i]);
    }
    EXPECT_GT(weighted, 0u) << "global surface rules must produce nontrivial splat weights";
}

// A single (untiled) terrain's bakes run their height and splat passes in row bands
// across the pool once the rect is large; the bands must reproduce the serial bake
// byte for byte, for the first full bake and for a later region edit, over the
// modifier kinds a scene combines (flatten, noise, paint, global rules, a spline path).
TEST(TerrainRegionBake, ParallelSingleTerrainModifierBakeMatchesSerial)
{
    constexpr uint32 kDim = 513; // 263,169 samples: above the parallel-dispatch threshold
    auto bake = [&](JobSystem::WorkStealingThreadPool* pool, std::vector<std::vector<float32>>& outHeights,
                    std::vector<std::vector<uint8>>& outSplats) {
        ScopedTerrainService scoped; // fresh services per run (sequential, not nested)
        if (SplineECS::SplineService::IsInitialized())
            SplineECS::SplineService::Shutdown();
        SplineECS::SplineService::Initialize();
        auto& svc = TerrainService::Get();
        auto& splineSvc = SplineECS::SplineService::Get();
        const TerrainHandle handle =
            CreateBakedTerrainWithBase(svc, Components::TerrainBaseSource::Flat, GUID{}, kDim);
        auto* data = svc.GetTerrainData(handle);

        ECS::World world;
        if (pool)
            world.SetJobSystem(pool);
        RegisterModifierLifecycleEvents(world);
        CreateTerrainEntity(world, handle);
        CreateGlobalRulesModifier(world);
        const auto flatten = CreateFlattenModifier(world, 30.0f, 40.0f, 20.0f);
        CreateNoiseModifier(world, -50.0f, 10.0f);
        {
            auto e = world.CreateEntity();
            Components::TerrainModifierVolume paintVol{};
            paintVol.Shape = Components::TerrainVolumeShape::Circle;
            paintVol.Radius = 20.0f;
            paintVol.Falloff = 5.0f;
            world.AddComponentImmediate<Components::TerrainModifierVolume>(e, paintVol);
            Components::TerrainPaintLayerEffect paint{};
            paint.LayerIndex = 1;
            paint.Strength = 0.8f;
            world.AddComponentImmediate<Components::TerrainPaintLayerEffect>(e, paint);
            Components::WorldTransform xf{};
            xf.Position.X = -30.0f;
            xf.Position.Z = -60.0f;
            world.AddComponentImmediate<Components::WorldTransform>(e, xf);
        }
        const SplineECS::SplineHandle splineHandle =
            splineSvc.CreateSpline(Spline::SplineType::CatmullRom, /*closed*/ false);
        auto* splineData = splineSvc.GetSplineData(splineHandle);
        for (int i = 0; i < 4; ++i)
            splineData->AddPoint(Mathematics::Vector3(-100.0f + 60.0f * static_cast<float32>(i), 0.0f,
                                                      80.0f - 20.0f * static_cast<float32>(i)),
                                 12.0f);
        splineSvc.RebuildCache(splineHandle);
        const auto path = world.CreateEntity();
        Components::SplineComponent splineComp{};
        splineComp.SplineDataIndex = splineHandle.Index();
        splineComp.SplineDataGeneration = splineHandle.Generation();
        world.AddComponentImmediate<Components::SplineComponent>(path, splineComp);
        Components::TerrainModifierVolume vol{};
        vol.Shape = Components::TerrainVolumeShape::SplinePath;
        vol.Falloff = 6.0f;
        world.AddComponentImmediate<Components::TerrainModifierVolume>(path, vol);
        Components::TerrainFlattenEffect pathFlatten{};
        pathFlatten.UseVolumeHeight = false;
        pathFlatten.TargetHeight = 12.0f;
        world.AddComponentImmediate<Components::TerrainFlattenEffect>(path, pathFlatten);
        world.AddComponentImmediate<Components::WorldTransform>(path, Components::WorldTransform{});

        TerrainModifierSystem system;
        const auto snapshot = [&]() {
            outHeights.emplace_back(data->Heightfield.GetRawSamples(),
                                    data->Heightfield.GetRawSamples() + data->Heightfield.GetSampleCount());
            outSplats.push_back(data->Splatmap);
        };
        system.Update(world, 1.0f / 60.0f); // the first bake of an open: full
        // The splat pass's 513 rows in 32-row bands, the last row in the 16th band: a pool must split
        // the pass, never run it whole.
        EXPECT_EQ(system.GetLastBakeBandCountForTests(), pool ? 16u : 0u);
        snapshot();
        // A wide region edit: the flatten grows past the threshold and moves.
        world.GetComponentForWrite<Components::TerrainModifierVolume>(flatten)->Radius = 110.0f;
        world.GetComponentForWrite<Components::WorldTransform>(flatten)->Position.X = 10.0f;
        system.Update(world, 1.0f / 60.0f);
        snapshot();
        SplineECS::SplineService::Shutdown();
    };

    std::vector<std::vector<float32>> hSerial, hParallel;
    std::vector<std::vector<uint8>> sSerial, sParallel;
    bake(nullptr, hSerial, sSerial);
    {
        // Declared before the pool: the job can still be inside set_value() after the wait returns.
        std::promise<void> started;
        JobSystem::WorkStealingThreadPool pool(4);
        JobSystem::JobCounter counter;
        auto workerStarted = started.get_future();
        pool.Run([&]() {
            started.set_value();
            bake(&pool, hParallel, sParallel);
        }, counter);
        // The bake runs on a worker, as the scheduler runs it; the main thread only joins.
        workerStarted.wait();
        pool.Wait(counter);
    }

    ASSERT_EQ(hSerial.size(), 2u);
    ASSERT_EQ(hParallel.size(), 2u);
    for (size_t i = 0; i < hSerial.size(); ++i)
    {
        ASSERT_EQ(hSerial[i].size(), hParallel[i].size());
        EXPECT_EQ(0, std::memcmp(hSerial[i].data(), hParallel[i].data(), hSerial[i].size() * sizeof(float32)))
            << "bake " << i << ": heightfield differs (parallel vs serial)";
        ASSERT_EQ(sSerial[i].size(), sParallel[i].size());
        EXPECT_EQ(0, std::memcmp(sSerial[i].data(), sParallel[i].data(), sSerial[i].size()))
            << "bake " << i << ": splatmap differs (parallel vs serial)";
        EXPECT_GT(WeightedTexelCount(sSerial[i]), 0u) << "the rules and the paint must weight the splat";
    }
}

// The min-texel gate both callers share: below kParallelBakeMinTexels the rectangle runs whole on
// the calling thread (a small grass edit never fans out); above it, it is cut into row bands.
TEST(TerrainRowBands, ASmallRectangleRunsWholeAndALargeOneIsSplitIntoBands)
{
    JobSystem::WorkStealingThreadPool pool(4);
    std::atomic<uint32> calls{0};
    std::atomic<uint32> rows{0};

    const BakeBandRegion small{0, 0, 32, 32};
    std::vector<std::array<int32, 4>> whole;
    const uint32 smallBands =
        RunRowBands(&pool, {&small, 1}, kBakeBandRows, ShortLastBand::Kept, [&whole](std::size_t, int32 minX, int32 maxX, int32 z0, int32 z1) {
            whole.push_back({minX, maxX, z0, z1});
        });
    EXPECT_EQ(smallBands, 0u);
    ASSERT_EQ(whole.size(), 1u);
    EXPECT_EQ(whole[0], (std::array<int32, 4>{0, 32, 0, 32}));

    const BakeBandRegion large{0, 0, 320, 320};
    const uint32 largeBands =
        RunRowBands(&pool, {&large, 1}, kBakeBandRows, ShortLastBand::Kept, [&calls, &rows](std::size_t, int32, int32, int32 z0, int32 z1) {
            calls.fetch_add(1);
            rows.fetch_add(static_cast<uint32>(z1 - z0 + 1));
        });
    EXPECT_EQ(largeBands, static_cast<uint32>((321 + kBakeBandRows - 1) / kBakeBandRows));
    EXPECT_EQ(calls.load(), static_cast<uint32>((321 + kBakeBandRows - 1) / kBakeBandRows));
    EXPECT_EQ(rows.load(), 321u);
}

// A cancel set during a band stops the region at the next band. On this thread the region runs in bands, so a tile
// compose that nobody will read ends one band after its owner cancels it, not at the end of the tile.
TEST(TerrainRowBands, ACancelSetDuringABandStopsTheRegionAtTheNextBand)
{
    const BakeBandRegion large{0, 0, 320, 320};
    std::atomic<bool> cancel{false};
    uint32 calls = 0;
    uint32 rows = 0;
    RunRowBands(nullptr, {&large, 1}, kBakeBandRows, ShortLastBand::Kept,
                [&cancel, &calls, &rows](std::size_t, int32, int32, int32 z0, int32 z1) {
                    ++calls;
                    rows += static_cast<uint32>(z1 - z0 + 1);
                    cancel.store(true);
                },
                &cancel);
    EXPECT_EQ(calls, 1u);
    EXPECT_EQ(rows, static_cast<uint32>(kBakeBandRows)) << "the rows after the cancel must not run";

    JobSystem::WorkStealingThreadPool pool(4);
    std::atomic<uint32> poolCalls{0};
    RunRowBands(&pool, {&large, 1}, kBakeBandRows, ShortLastBand::Kept,
                [&poolCalls](std::size_t, int32, int32, int32, int32) { poolCalls.fetch_add(1); }, &cancel);
    EXPECT_EQ(poolCalls.load(), 0u) << "no band of the pool starts after the cancel";
}

// The splat counts of the first bake of a single terrain of 513 x 513 samples over `worldSize`
// meters, with the global surface rules, run on a pool worker as the scheduler runs it.
TerrainModifierSystem::SplatBakeCounts SingleTerrainFirstSplatCounts(float32 worldSize)
{
    constexpr uint32 kDim = 513;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    Terrain::TerrainConfig cfg = MakeTestConfig(kDim);
    cfg.WorldSizeX = worldSize;
    cfg.WorldSizeZ = worldSize;
    const TerrainHandle handle = svc.CreateTerrain(cfg);
    auto* data = svc.GetTerrainData(handle);
    const int32 last = static_cast<int32>(kDim) - 1;
    FillHeightfieldBaseRegion(data->Heightfield, Components::TerrainBaseSource::Flat, nullptr, 0, 0, last, last);
    data->MarkFullDirty();
    svc.RebuildQuadtree(handle);
    data->ResetSplatmapAndCommitRange();

    TerrainModifierSystem::SplatBakeCounts counts;
    std::promise<void> started; // declared before the pool: the job can still be in set_value() after the wait
    JobSystem::WorkStealingThreadPool pool(4);
    ECS::World world;
    world.SetJobSystem(&pool);
    RegisterModifierLifecycleEvents(world);
    const ECS::EntityHandle entity = CreateTerrainEntity(world, handle);
    world.GetComponentForWrite<Components::Terrain>(entity)->SizeX = worldSize;
    world.GetComponentForWrite<Components::Terrain>(entity)->SizeZ = worldSize;
    CreateGlobalRulesModifier(world);
    TerrainModifierSystem system;
    JobSystem::JobCounter counter;
    auto workerStarted = started.get_future();
    pool.Run([&]() {
        started.set_value();
        system.Update(world, 1.0f / 60.0f);
        counts = system.GetLastSplatBakeCountsForTests();
    }, counter);
    workerStarted.wait();
    pool.Wait(counter);
    return counts;
}

// A splat band measures its rows plus the border box radius above and below them. Bands of at least
// 8 r rows keep the rows measured within a quarter more than the rows baked, at 2 samples per meter
// (radius 2) and at 16 (radius 16) alike.
TEST(TerrainRegionBake, SplatBandsMeasureAtMostAQuarterMoreRowsThanTheyBakeAtEveryRadius)
{
    for (const float32 worldSize : {256.0f, 32.0f})
    {
        const TerrainModifierSystem::SplatBakeCounts counts = SingleTerrainFirstSplatCounts(worldSize);
        SCOPED_TRACE(::testing::Message() << "world size " << worldSize << " m, 513 samples");
        ASSERT_EQ(counts.Texels, 513ull * 513ull);
        EXPECT_GE(counts.MeasuredSamples, counts.Texels) << "the rules measured less than they baked";
        EXPECT_LE(counts.MeasuredSamples * 4u, counts.Texels * 5u)
            << "the bands measured " << counts.MeasuredSamples << " samples for " << counts.Texels << " texels";
    }
}

// The splat counts of a rules edit on a tiled terrain one tile wide and two tiles deep at
// `samplesPerMeter`, with the global surface rules, run on a pool worker as the scheduler runs it.
TerrainModifierSystem::SplatBakeCounts TwoTileRulesEditSplatCounts(float32 samplesPerMeter)
{
    constexpr float32 kTileIntervals = 1024.0f;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const float32 tileWorld = kTileIntervals / samplesPerMeter;
    TiledTerrainConfig cfg{};
    cfg.Base = TerrainTests::GeneratedNoiseBase();
    cfg.WorldSizeX = tileWorld;
    cfg.WorldSizeZ = 2.0f * tileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = samplesPerMeter;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    TiledTerrainData* tiled = svc.GetTiledTerrainData(handle);
    for (uint32 z = 0; z < tiled->Config.TilesPerAxisZ; ++z)
        for (uint32 x = 0; x < tiled->Config.TilesPerAxisX; ++x)
            svc.LoadTile(handle, TileCoord{static_cast<int32>(x), static_cast<int32>(z)})->LodState =
                TileLodState::Full;

    TerrainModifierSystem::SplatBakeCounts counts;
    std::promise<void> started; // declared before the pool: the job can still be in set_value() after the wait
    JobSystem::WorkStealingThreadPool pool(4);
    ECS::World world;
    world.SetJobSystem(&pool);
    RegisterModifierLifecycleEvents(world);
    const ECS::EntityHandle entity = CreateTiledTerrainEntity(world, handle, 1u);
    Components::Terrain* terrain = world.GetComponentForWrite<Components::Terrain>(entity);
    terrain->SizeX = tiled->Config.WorldSizeX;
    terrain->SizeZ = tiled->Config.WorldSizeZ;
    // The tiles sit at the entity's corner, so the entity is centered on the corner that the tiles hold.
    Components::WorldTransform* transform = world.GetComponentForWrite<Components::WorldTransform>(entity);
    transform->Position.X = tiled->Corner().Float32X() + tiled->Config.WorldSizeX * 0.5f;
    transform->Position.Z = tiled->Corner().Float32Z() + tiled->Config.WorldSizeZ * 0.5f;
    const ECS::EntityHandle rules = CreateGlobalRulesModifier(world);
    TerrainModifierSystem system;
    JobSystem::JobCounter counter;
    auto workerStarted = started.get_future();
    pool.Run([&]() {
        started.set_value();
        system.Update(world, 1.0f / 60.0f);
        world.GetComponentForWrite<Components::TerrainSurfaceRulesEffect>(rules)->Rules[0].Conditions[0].Max =
            0.4f * kTiledHeightScale;
        system.Update(world, 1.0f / 60.0f);
        counts = system.GetLastSplatBakeCountsForTests();
    }, counter);
    workerStarted.wait();
    pool.Wait(counter);
    return counts;
}

// A tile of 1025 rows has one row left after its full bands. That row joins the band before it, so a
// tiled bake whose bands measure into the next tile also keeps the rows measured within a quarter
// more than the rows baked (radius 32 at 32 samples per meter).
TEST(TerrainRegionBake, TiledSplatBandsMeasureAtMostAQuarterMoreRowsThanTheyBake)
{
    constexpr float32 kSamplesPerMeter = 32.0f;
    ASSERT_EQ(SurfaceRuleBorderRadius(1.0f / kSamplesPerMeter), 32u);
    const TerrainModifierSystem::SplatBakeCounts counts = TwoTileRulesEditSplatCounts(kSamplesPerMeter);
    ASSERT_EQ(counts.Texels, 2ull * 1025ull * 1025ull) << "the rules edit did not re-bake both 1025 x 1025 tiles";
    EXPECT_GE(counts.MeasuredSamples, counts.Texels) << "the rules measured less than they baked";
    EXPECT_LE(counts.MeasuredSamples * 4u, counts.Texels * 5u)
        << "the bands measured " << counts.MeasuredSamples << " samples for " << counts.Texels << " texels";
}

// INCREMENTAL MIN/MAX BYTE-IDENTITY: after each region edit, the per-tile
// CachedMin/MaxH the incremental block grid produces must equal an exhaustive
// full-tile min/max scan — the invariant that lets the O(region) refresh replace
// the O(tile-samples) rescan without drifting the splat normalization range. The
// stroke raises (grows the max) then lowers past the noise band (shrinks a tile's
// max — the case a naive union would miss), across tiles, so both directions and
// the multi-tile aggregate are exercised. A drifted range would also surface as a
// splat mismatch in TiledRegionBakeMatchesFullBake; this pins the range directly.
TEST(TerrainRegionBake, IncrementalTileRangeMatchesFullScan)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    constexpr uint32 kTilesX = 2;
    const auto handle = CreateResidentTiledTerrain(svc, kTilesX);
    auto* tiled = svc.GetTiledTerrainData(handle);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, kTilesX);
    auto mod = CreateFlattenModifier(world, 200.0f, 200.0f, 400.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // full bake

    auto verifyAllTiles = [&](const char* stage) {
        for (auto& [coord, tilePtr] : tiled->Tiles)
        {
            if (!tilePtr || tilePtr->LodState != TileLodState::Full)
                continue;
            const auto& hf = tilePtr->Heightfield();
            const std::size_t count = hf.GetSampleCount();
            if (count == 0)
                continue;
            const float32* s = hf.GetRawSamples();
            float32 lo = s[0], hi = s[0];
            for (std::size_t i = 1; i < count; ++i)
            {
                lo = std::min(lo, s[i]);
                hi = std::max(hi, s[i]);
            }
            EXPECT_FLOAT_EQ(tilePtr->CachedMinH, lo)
                << stage << " tile (" << coord.X << "," << coord.Z << ") min drifted";
            EXPECT_FLOAT_EQ(tilePtr->CachedMaxH, hi)
                << stage << " tile (" << coord.X << "," << coord.Z << ") max drifted";
        }
    };
    verifyAllTiles("full-bake");

    // Sweep the flatten across tiles, first raising the target (grows the max), then
    // dropping it well below the noise band (a lowering dab that removes a tile's
    // current max — the region patch must re-aggregate the surviving blocks exactly).
    const float32 targets[] = {450.0f, 900.0f, -300.0f, 120.0f, -50.0f};
    float32 px = 200.0f;
    for (float32 target : targets)
    {
        px += 140.0f;
        auto* xf = world.GetComponentForWrite<Components::WorldTransform>(mod);
        xf->Position.X = px;
        xf->Position.Z = 260.0f;
        auto* fm = world.GetComponentForWrite<Components::TerrainFlattenEffect>(mod);
        fm->TargetHeight = target;
        system.Update(world, 1.0f / 60.0f);
        verifyAllTiles("region-edit");
    }
}

// REGION-PROPORTIONALITY: an edit inside one tile re-bakes exactly that tile.
// Pre-fix (full re-bake of every resident tile) bumps EVERY tile's version, so
// the untouched-tile assertion fails on old code.
TEST(TerrainRegionBake, TiledRegionEditTouchesOnlyIntersectedTile)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const auto handle = CreateResidentTiledTerrain(svc, /*tilesX*/ 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_EQ(tiled->Config.TilesPerAxisX, 2u);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    // Tile (0,0) spans world x in [0,1024]; place the modifier well inside it.
    auto mod = CreateFlattenModifier(world, 300.0f, 400.0f, 20.0f);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // full bake (no baseline yet)

    const uint64 v00 = Tile(tiled, 0, 0)->HeightfieldVersion;
    const uint64 v10 = Tile(tiled, 1, 0)->HeightfieldVersion;
    ASSERT_GT(v00, 0u);
    ASSERT_GT(v10, 0u);

    // Move the modifier, staying inside tile (0,0): a region bake.
    auto* xf = world.GetComponentForWrite<Components::WorldTransform>(mod);
    ASSERT_NE(xf, nullptr);
    xf->Position.X = 340.0f;
    xf->Position.Z = 360.0f;
    system.Update(world, 1.0f / 60.0f);

    EXPECT_GT(Tile(tiled, 0, 0)->HeightfieldVersion, v00) << "edited tile must re-bake";
    EXPECT_EQ(Tile(tiled, 1, 0)->HeightfieldVersion, v10) << "untouched tile must NOT re-bake";
}

// RESIDENCY-INDEPENDENCE of baked heights. A tile's height content is a pure
// function of (world position, modifier stack): the tiled base is world-space
// noise addressed by world XZ, and ApplyHeightModifiers evaluates every effect at
// terrainOrigin + index * spacing. Neither reads a neighbour. So the same tile
// must bake bit-identically whether the rest of the terrain is resident or not.
//
// This is the property any camera-independent ground source rests on: it says the
// heights a far-away tile WOULD hold can be computed without streaming it in.
TEST(TerrainRegionBake, TileHeightsDoNotDependOnNeighbourResidency)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    // The modifier straddles the tile boundary at x = 1024 so tile (1,0) carries
    // both base noise and modifier-applied samples — a tile that agreed only on
    // untouched noise would prove nothing about the modifier stack.
    constexpr float32 kModX = kTiledTileWorld;
    constexpr float32 kModZ = 500.0f;

    // A: both tiles resident.
    const auto handleA = CreateResidentTiledTerrain(svc, 2);
    auto* tiledA = svc.GetTiledTerrainData(handleA);
    ASSERT_NE(tiledA, nullptr);
    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTiledTerrainEntity(worldA, handleA, 2);
    CreateFlattenModifier(worldA, kModX, kModZ, 20.0f);
    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f);

    // B: same terrain and same modifier, but ONLY tile (1,0) ever streamed in —
    // the state a camera parked far from tile (0,0) leaves behind.
    TiledTerrainConfig cfg{};
    cfg.Base = TerrainTests::GeneratedNoiseBase();
    cfg.WorldSizeX = 2.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handleB = svc.CreateTiledTerrain(cfg);
    auto* tiledB = svc.GetTiledTerrainData(handleB);
    ASSERT_NE(tiledB, nullptr);
    svc.LoadTile(handleB, TileCoord{1, 0})->LodState = TileLodState::Full;
    ASSERT_EQ(tiledB->Tiles.size(), 1u) << "tile (0,0) must be absent, not merely Empty";

    ECS::World worldB;
    RegisterModifierLifecycleEvents(worldB);
    CreateTiledTerrainEntity(worldB, handleB, 2);
    CreateFlattenModifier(worldB, kModX, kModZ, 20.0f);
    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    auto* ta = Tile(tiledA, 1, 0);
    auto* tb = Tile(tiledB, 1, 0);
    ASSERT_EQ(ta->Heightfield().GetSampleCount(), tb->Heightfield().GetSampleCount());
    ASSERT_GT(ta->Heightfield().GetSampleCount(), 0u);
    EXPECT_EQ(0, std::memcmp(ta->Heightfield().GetRawSamples(), tb->Heightfield().GetRawSamples(),
                             ta->Heightfield().GetSampleCount() * sizeof(float32)))
        << "tile (1,0) baked differently with its neighbour absent";

    // Positive control: the modifier really did reach this tile, so the memcmp
    // above compared modifier-applied samples and not just untouched base noise.
    const auto* base = ta->Heightfield().GetRawSamples();
    const float32 flattenNormalized = 20.0f / kTiledHeightScale;
    bool anyFlattened = false;
    for (uint32 i = 0; i < ta->Heightfield().GetSampleCount() && !anyFlattened; ++i)
        anyFlattened = std::fabs(base[i] - flattenNormalized) < 1.0e-4f;
    EXPECT_TRUE(anyFlattened) << "the straddling modifier never reached tile (1,0)";
}

// Two adjacent tiles hold the same bits on the samples they share, at a spacing that is a power of
// two and at one that is not: each tile composes a sample from its world position alone.
TEST(TerrainRegionBake, AdjacentTilesHoldTheSameBitsOnTheirSharedSamples)
{
    for (const float32 samplesPerMeter : {2.0f, 3.0f})
    {
        ScopedTerrainService scoped;
        auto& svc = TerrainService::Get();
        const auto handle = CreateResidentTiledTerrain(svc, 1, samplesPerMeter);
        auto* tiled = svc.GetTiledTerrainData(handle);
        ASSERT_NE(tiled, nullptr);
        ASSERT_GE(tiled->Config.TilesPerAxisX, 2u);

        ECS::World world;
        RegisterModifierLifecycleEvents(world);
        CreateTiledTerrainEntity(world, handle, 1);
        const float32 seamX = TileWorldOrigin(tiled->Corner().Float32X(), 1, tiled->Config.TileWorldSize);
        CreateFlattenModifier(world, seamX, 0.5f * tiled->Config.TileWorldSize, 20.0f);
        TerrainModifierSystem system;
        system.Update(world, 1.0f / 60.0f);

        const Terrain::HeightfieldData& left = Tile(tiled, 0, 0)->Heightfield();
        const Terrain::HeightfieldData& right = Tile(tiled, 1, 0)->Heightfield();
        const uint32 last = left.GetWidth() - 1u;
        uint32 flattened = 0;
        for (uint32 z = 0; z < left.GetHeight(); ++z)
        {
            ASSERT_EQ(std::bit_cast<uint32>(left.GetSample(last, z)), std::bit_cast<uint32>(right.GetSample(0u, z)))
                << samplesPerMeter << " samples per meter, shared sample at z " << z;
            if (std::fabs(left.GetSample(last, z) - 20.0f / kTiledHeightScale) < 1.0e-4f)
                ++flattened;
        }
        EXPECT_GT(flattened, 0u) << "the flatten on the seam reached no shared sample";
    }
}

// A height scale of 0 maps every normalized height to the terrain's origin, so a height effect has no range to write
// into: the tile keeps its base heights, all finite. A subnormal scale is also a scale the bake cannot divide by. The
// scale of 64 is the control that the effects reach the tile.
TEST(TerrainRegionBake, AHeightScaleTheBakeCannotDivideByKeepsTheBaseHeightsUnderAHeightOffsetAndANoise)
{
    for (const float32 heightScale : {kTiledHeightScale, 0.0f, std::numeric_limits<float32>::denorm_min()})
    {
        ScopedTerrainService scoped;
        auto& svc = TerrainService::Get();
        const auto handle = CreateResidentTiledTerrain(svc, 1, 0.25f);
        auto* tiled = svc.GetTiledTerrainData(handle);
        ASSERT_NE(tiled, nullptr);
        const Terrain::HeightfieldData& field = Tile(tiled, 0, 0)->Heightfield();
        const std::vector<float32> base(field.GetRawSamples(), field.GetRawSamples() + field.GetSampleCount());

        ECS::World world;
        RegisterModifierLifecycleEvents(world);
        const ECS::EntityHandle terrain = CreateTiledTerrainEntity(world, handle, 1);
        world.GetComponentForWrite<Components::Terrain>(terrain)->HeightScale = heightScale;
        const ECS::EntityHandle volume = world.CreateEntity();
        Components::TerrainModifierVolume shape{};
        shape.Shape = Components::TerrainVolumeShape::Global;
        world.AddComponentImmediate<Components::TerrainModifierVolume>(volume, shape);
        world.AddComponentImmediate<Components::WorldTransform>(volume, Components::WorldTransform{});
        Components::TerrainHeightOffsetEffect offset{};
        offset.Offset = 5.0f;
        world.AddComponentImmediate<Components::TerrainHeightOffsetEffect>(volume, offset);
        Components::TerrainNoiseEffect noise{};
        noise.StackOrder = 1;
        world.AddComponentImmediate<Components::TerrainNoiseEffect>(volume, noise);
        TerrainModifierSystem system;
        system.Update(world, 1.0f / 60.0f);

        ASSERT_TRUE(Tile(tiled, 0, 0)->ModifiersApplied) << "height scale " << heightScale;
        const std::vector<float32> baked(field.GetRawSamples(), field.GetRawSamples() + field.GetSampleCount());
        if (heightScale == kTiledHeightScale)
        {
            EXPECT_NE(baked, base) << "the height effects did not reach the tile at height scale " << heightScale;
            continue;
        }
        const auto notFinite = std::count_if(baked.begin(), baked.end(), [](float32 h) { return !std::isfinite(h); });
        EXPECT_EQ(notFinite, 0) << "samples that are not finite at height scale " << heightScale;
        EXPECT_EQ(baked, base) << "a height effect changed the heights at height scale " << heightScale;
    }
}

// THE COMPOSED-GROUND ORACLE. ComposeTiledGroundBlock answers ground queries for
// tiles the camera never streamed in, so what it returns has to be what a resident
// tile holds — otherwise water would be built against a bed the terrain does not
// render. Composed block vs. the baked tile store, across a tile seam, bit for bit.
TEST(TerrainRegionBake, ComposedGroundBlockMatchesTheBakedTiles)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    // A corner off the world origin, not the same on X and Z: the block must place tiles from it.
    constexpr float32 kOriginX = 2048.0f;
    constexpr float32 kOriginZ = -1024.0f;
    const auto handle = CreateResidentTiledTerrain(svc, 2, 1.0f, kOriginX, kOriginZ);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    // On the seam, so the block reads modifier-applied samples from BOTH tiles.
    CreateFlattenModifier(world, kOriginX + kTiledTileWorld, kOriginZ + 300.0f, 20.0f);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    const int64 interior = static_cast<int64>(tiled->Config.TileConfig.HeightmapWidth) - 1;
    ASSERT_GT(interior, 0);

    // A block straddling the seam at global index `interior`.
    const int64 firstX = interior - 40;
    const int64 firstZ = 260;
    constexpr uint32 kCountX = 96;
    constexpr uint32 kCountZ = 24;

    std::vector<float32> composed;
    ASSERT_TRUE(system.ComposeTiledGroundBlock(*tiled, kTiledHeightScale, /*terrainOriginY*/ 0.0f,
                                               firstX, firstZ, kCountX, kCountZ, composed));
    ASSERT_EQ(composed.size(), static_cast<std::size_t>(kCountX) * kCountZ);

    uint32 compared = 0;
    for (uint32 j = 0; j < kCountZ; ++j)
        for (uint32 i = 0; i < kCountX; ++i)
        {
            const int64 gx = firstX + i;
            const int64 gz = firstZ + j;
            const int32 tx = static_cast<int32>(gx / interior);
            const int32 ix = static_cast<int32>(gx % interior);
            const float32 baked = Tile(tiled, tx, static_cast<int32>(gz / interior))
                                      ->Heightfield().GetSample(static_cast<uint32>(ix),
                                                              static_cast<uint32>(gz % interior));
            ASSERT_EQ(composed[static_cast<std::size_t>(j) * kCountX + i], baked)
                << "composed ground differs from the baked tile at global (" << gx << "," << gz
                << ") — tile " << tx << " sample " << ix;
            ++compared;
        }
    EXPECT_EQ(compared, kCountX * kCountZ);

    // Positive control: the block really did span the seam and really did carry
    // flattened samples, so the comparison above was not over untouched noise.
    ASSERT_LT(firstX, interior);
    ASSERT_GT(firstX + static_cast<int64>(kCountX) - 1, interior);
    const float32 flattenNormalized = 20.0f / kTiledHeightScale;
    bool anyFlattened = false;
    for (float32 v : composed)
        if (std::fabs(v - flattenNormalized) < 1.0e-4f) { anyFlattened = true; break; }
    EXPECT_TRUE(anyFlattened) << "the seam modifier never reached the composed block";
}

// The block must compose the same heights with NOTHING resident — that is the whole
// point of it. Same terrain, same modifier, zero loaded tiles.
TEST(TerrainRegionBake, ComposedGroundBlockNeedsNoResidentTile)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const auto residentHandle = CreateResidentTiledTerrain(svc, 2);
    auto* resident = svc.GetTiledTerrainData(residentHandle);
    ASSERT_NE(resident, nullptr);
    ECS::World residentWorld;
    RegisterModifierLifecycleEvents(residentWorld);
    CreateTiledTerrainEntity(residentWorld, residentHandle, 2);
    CreateFlattenModifier(residentWorld, kTiledTileWorld, 300.0f, 20.0f);
    TerrainModifierSystem residentSystem;
    residentSystem.Update(residentWorld, 1.0f / 60.0f);

    // The same terrain with no tile ever loaded.
    TiledTerrainConfig cfg{};
    cfg.Base = TerrainTests::GeneratedNoiseBase();
    cfg.WorldSizeX = 2.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle emptyHandle = svc.CreateTiledTerrain(cfg);
    auto* empty = svc.GetTiledTerrainData(emptyHandle);
    ASSERT_NE(empty, nullptr);
    ASSERT_TRUE(empty->Tiles.empty()) << "this arm must compose with zero residency";

    ECS::World emptyWorld;
    RegisterModifierLifecycleEvents(emptyWorld);
    CreateTiledTerrainEntity(emptyWorld, emptyHandle, 2);
    CreateFlattenModifier(emptyWorld, kTiledTileWorld, 300.0f, 20.0f);
    TerrainModifierSystem emptySystem;
    emptySystem.Update(emptyWorld, 1.0f / 60.0f);

    const int64 interior = static_cast<int64>(cfg.TileConfig.HeightmapWidth) - 1;
    const int64 firstX = interior - 40;
    constexpr uint32 kCountX = 96;
    constexpr uint32 kCountZ = 24;

    std::vector<float32> fromResident;
    std::vector<float32> fromEmpty;
    ASSERT_TRUE(residentSystem.ComposeTiledGroundBlock(*resident, kTiledHeightScale, 0.0f, firstX,
                                                       260, kCountX, kCountZ, fromResident));
    ASSERT_TRUE(emptySystem.ComposeTiledGroundBlock(*empty, kTiledHeightScale, 0.0f, firstX, 260,
                                                    kCountX, kCountZ, fromEmpty));
    ASSERT_EQ(fromResident.size(), fromEmpty.size());
    EXPECT_EQ(0, std::memcmp(fromResident.data(), fromEmpty.data(),
                             fromResident.size() * sizeof(float32)))
        << "composing over an unstreamed terrain produced different ground";
}

// THE BAKE-VS-PAGES ORACLE (Q1 (a)). A modified tiled terrain pages: its height pages are its base
// pages plus the modifier overlay, so at level 0 they must be the baked tiles the unpaged path
// renders. Two flatten modifiers, one on the tile seam; every level-0 page against the tiles.
TEST(TerrainRegionBake, TwoModifiersReachTheHeightPagesAsTheyReachTheBakedTiles)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreateFlattenModifier(world, kTiledTileWorld, 300.0f, 20.0f);
    CreateFlattenModifier(world, 0.5f * kTiledTileWorld, 120.0f, 35.0f);
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap; // the driver's: the terrain would page
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_TRUE(tiled->PageOverlayCurrent);
    ASSERT_NE(tiled->PageOverlay, nullptr) << "two height modifiers reach the terrain";

    // The driver's page source for a noise base: the generated provider over the tile lattice.
    PageStreaming::GeneratedHeightLattice lattice;
    lattice.Source = PageStreaming::GeneratedHeightSource::Noise;
    lattice.TerrainOriginX = tiled->Corner().Float32X();
    lattice.TerrainOriginZ = tiled->Corner().Float32Z();
    lattice.TileWorldSize = tiled->Config.TileWorldSize;
    lattice.TileSamples = tiled->Config.TileConfig.HeightmapWidth;
    lattice.TilesX = tiled->Config.TilesPerAxisX;
    lattice.TilesZ = tiled->Config.TilesPerAxisZ;
    const PageStreaming::GeneratedHeightPageProvider provider(lattice);
    ASSERT_FALSE(provider.Levels().empty());
    const PageStreaming::PageStoreLevel& level0 = provider.Levels().front();

    const uint32 interior = tiled->Config.TileConfig.HeightmapWidth - 1u;
    std::vector<float32> page(PageStreaming::kPageSampleCount);
    float32 worst = 0.0f;
    uint32 modifiedSamples = 0;
    for (uint32 pz = 0; pz < level0.PagesZ; ++pz)
        for (uint32 px = 0; px < level0.PagesX; ++px)
        {
            const PageStreaming::PageAddress address{0, 0, px, pz};
            ASSERT_TRUE(provider.FillPage(address, page));
            tiled->PageOverlay->ApplyToPage(address, page);
            for (uint32 j = 0; j < PageStreaming::kPageOwnedSamples; ++j)
                for (uint32 i = 0; i < PageStreaming::kPageOwnedSamples; ++i)
                {
                    const uint32 gx = px * PageStreaming::kPageOwnedSamples + i;
                    const uint32 gz = pz * PageStreaming::kPageOwnedSamples + j;
                    if (gx >= level0.SamplesX || gz >= level0.SamplesZ)
                        continue;
                    const uint32 tx = std::min(gx / interior, tiled->Config.TilesPerAxisX - 1u);
                    const uint32 tz = std::min(gz / interior, tiled->Config.TilesPerAxisZ - 1u);
                    const float32 baked = Tile(tiled, static_cast<int32>(tx), static_cast<int32>(tz))
                                              ->Heightfield().GetSample(gx - tx * interior, gz - tz * interior);
                    const float32 paged = page[(j + PageStreaming::kPageApronSamples) * PageStreaming::kPageStrideSamples +
                                               i + PageStreaming::kPageApronSamples];
                    worst = std::max(worst, std::fabs(paged - baked));
                    if (std::fabs(baked - 20.0f / kTiledHeightScale) < 1.0e-4f ||
                        std::fabs(baked - 35.0f / kTiledHeightScale) < 1.0e-4f)
                        ++modifiedSamples;
                }
        }
    // The generated level 0 is the tile fill bit for bit; the overlay adds baked minus base in float.
    EXPECT_LE(worst, 1.0e-6f) << "a level-0 page differs from the baked tile under it";
    EXPECT_GT(modifiedSamples, 100u) << "the comparison never reached a flattened sample";
}

// The noise lattice of a tiled terrain made by CreateResidentTiledTerrain: the driver's page
// source for a noise base, whose level 0 is the tiles' samples bit for bit.
PageStreaming::GeneratedHeightLattice TileNoiseLattice(const TiledTerrainData& tiled)
{
    PageStreaming::GeneratedHeightLattice lattice;
    lattice.Source = PageStreaming::GeneratedHeightSource::Noise;
    lattice.TerrainOriginX = tiled.Corner().Float32X();
    lattice.TerrainOriginZ = tiled.Corner().Float32Z();
    lattice.TileWorldSize = tiled.Config.TileWorldSize;
    lattice.TileSamples = tiled.Config.TileConfig.HeightmapWidth;
    lattice.TilesX = tiled.Config.TilesPerAxisX;
    lattice.TilesZ = tiled.Config.TilesPerAxisZ;
    return lattice;
}

std::vector<PageStreaming::PageStoreLevel> TileLatticeLevels(const TiledTerrainData& tiled)
{
    const PageStreaming::PageStoreHeader header =
        MakeSurfaceStoreHeader(tiled.Config, PageStreaming::PageFieldKind::Splat, 0u);
    return PageStreaming::BuildPageStoreLevels(header.SamplesX, header.SamplesZ);
}

// The tile bake's splat at level-0 sample (gx, gz), from the tile that owns the sample.
const uint8* TileSplatTexel(TiledTerrainData& tiled, uint32 gx, uint32 gz)
{
    const uint32 interior = tiled.Config.TileConfig.HeightmapWidth - 1u;
    const uint32 tx = std::min(gx / interior, tiled.Config.TilesPerAxisX - 1u);
    const uint32 tz = std::min(gz / interior, tiled.Config.TilesPerAxisZ - 1u);
    const TerrainTileData* tile = Tile(&tiled, static_cast<int32>(tx), static_cast<int32>(tz));
    return &tile->Splatmap[(static_cast<std::size_t>(gz - tz * interior) * tile->SplatmapWidth + (gx - tx * interior)) *
                           4u];
}

// The count of the level-0 surface samples of `tiled`. A comparison of every level-0 page counts the samples of the
// page aprons again, so it reaches this count also when it skips the tile seams, but not when it lacks an inner page.
std::size_t Level0SampleCount(const TiledTerrainData& tiled)
{
    const PageStreaming::PageStoreLevel level0 = TileLatticeLevels(tiled).front();
    return static_cast<std::size_t>(level0.SamplesX) * level0.SamplesZ;
}

// Counts of a comparison of surface pages against the tile bake.
struct SplatPageComparison
{
    std::size_t Compared = 0;
    std::size_t Weighted = 0;
    std::size_t Sloped = 0; // texels the slope row of CreateSeamRulesModifier reached
};

// Expects level-0 surface page (px, pz) to hold the tile bake's splat at every stride texel inside
// the terrain, the texels on and beside a tile seam too: the tile bake and the page bake both read
// the heights across the seam for the slope and the border box.
void ExpectSplatPageMatchesTiles(TiledTerrainData& tiled, uint32 px, uint32 pz, std::span<const uint8> page,
                                 SplatPageComparison& comparison)
{
    const PageStreaming::PageStoreLevel level0 = TileLatticeLevels(tiled).front();
    constexpr uint32 kStride = PageStreaming::kPageStrideSamples;
    ASSERT_EQ(page.size(), static_cast<std::size_t>(PageStreaming::kPageSampleCount) * 4u);
    for (uint32 j = 0; j < kStride; ++j)
        for (uint32 i = 0; i < kStride; ++i)
        {
            const int64 sx = static_cast<int64>(px) * PageStreaming::kPageOwnedSamples + i - 1;
            const int64 sz = static_cast<int64>(pz) * PageStreaming::kPageOwnedSamples + j - 1;
            if (sx < 0 || sz < 0 || sx >= level0.SamplesX || sz >= level0.SamplesZ)
                continue;
            const uint32 gx = static_cast<uint32>(sx);
            const uint32 gz = static_cast<uint32>(sz);
            const uint8* paged = &page[(static_cast<std::size_t>(j) * kStride + i) * 4u];
            ASSERT_TRUE(std::equal(paged, paged + 4, TileSplatTexel(tiled, gx, gz)))
                << "page (" << px << ", " << pz << ") stride texel (" << i << ", " << j << ")";
            ++comparison.Compared;
            if (paged[1] != 0u)
                ++comparison.Weighted;
            if (paged[2] != 0u)
                ++comparison.Sloped;
        }
}

// A global rules volume with the height row of CreateGlobalRulesModifier and a slope row on slot 2.
// The slope row reads the heights one sample past each texel, so it differs at a tile seam when a
// tile bake clamps its slope at the tile's edge (#5027).
ECS::EntityHandle CreateSeamRulesModifier(ECS::World& world)
{
    Components::TerrainSurfaceRulesEffect rules{};
    AddBandRule(rules, /*materialSlot*/ 1, Components::TerrainRuleConditionKind::HeightMeters,
                0.2f * kHeightScale, 0.8f * kHeightScale, 0.05f * kHeightScale);
    AddBandRule(rules, /*materialSlot*/ 2, Components::TerrainRuleConditionKind::SlopeDegrees, 6.0f, 90.0f, 3.0f);
    return CreateGlobalRulesVolume(world, rules);
}

// A level-0 surface page's splat is the tile bake's splat at the same samples, bit for bit, apron
// included, on and beside a tile seam too. At 2 samples/m the border box reaches two samples
// across the seam, and the slope row reads one sample across it.
TEST(TerrainRegionBake, ALevel0SurfacePageHoldsTheTileBakesSplatBitForBit)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 1, 2.0f); // two tiles a side
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 1);
    CreateSeamRulesModifier(world);
    CreateFlattenModifier(world, 0.5f * kTiledTileWorld, 300.0f, 20.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_TRUE(tiled->ResidentSplatsBaked);
    const std::shared_ptr<const TerrainSurfaceBakeInputs> inputs =
        system.SnapshotSurfaceBake(*tiled, tiled->Config.HeightScale, {});

    const uint32 interior = tiled->Config.TileConfig.HeightmapWidth - 1u;
    const uint32 tilesX = tiled->Config.TilesPerAxisX;
    const uint32 tilesZ = tiled->Config.TilesPerAxisZ;
    const auto ownerTile = [&](uint32 gx, uint32 gz) {
        return Tile(tiled, static_cast<int32>(std::min(gx / interior, tilesX - 1u)),
                    static_cast<int32>(std::min(gz / interior, tilesZ - 1u)));
    };
    const auto tileLocal = [&](uint32 g, uint32 tiles) { return g - std::min(g / interior, tiles - 1u) * interior; };

    const PageStreaming::PageStoreLevel level0 = TileLatticeLevels(*tiled).front();
    SplatPageComparison comparison;
    std::vector<uint8> page;
    for (uint32 pz = 0; pz < level0.PagesZ; ++pz)
        for (uint32 px = 0; px < level0.PagesX; ++px)
        {
            SurfaceHeightWindow window;
            window.Rect = SurfaceHeightRect(level0, px, pz, PageStreaming::PageFieldFormat::Rgba8,
                                            SurfacePageSpacingMeters(tiled->Config, 0u));
            for (uint32 gz = window.Rect.MinZ; gz <= window.Rect.MaxZ; ++gz)
                for (uint32 gx = window.Rect.MinX; gx <= window.Rect.MaxX; ++gx)
                    window.Heights.push_back(ownerTile(gx, gz)->Heightfield().GetSample(tileLocal(gx, tilesX),
                                                                                       tileLocal(gz, tilesZ)));
            ASSERT_TRUE(TerrainModifierSystem::BakeSurfaceSplatPage(*inputs, PageStreaming::PageAddress{0, 0, px, pz},
                                                                     level0, window, page));
            ExpectSplatPageMatchesTiles(*tiled, px, pz, page, comparison);
            if (HasFatalFailure())
                return;
        }
    EXPECT_GE(comparison.Compared, Level0SampleCount(*tiled));
    EXPECT_GT(comparison.Weighted, 1000u) << "the rules never reached a compared texel";
    EXPECT_GT(comparison.Sloped, 1000u) << "the slope row never reached a compared texel";
}

// A flatten of radius 20 m and a falloff of 0.5 m at (seamX - 21.25, z): its footprint stops 0.75 m
// before world x `seamX`, inside the reach of a border box of 1 m and the slope's 0.5 m past it.
ECS::EntityHandle CreateFlattenBesideSeam(ECS::World& world, float32 seamX, float32 z)
{
    const ECS::EntityHandle e = CreateFlattenModifier(world, seamX - 21.25f, z, 20.0f, 20.0f);
    world.GetComponentForWrite<Components::TerrainModifierVolume>(e)->Falloff = 0.5f;
    return e;
}

// The side of a tile of the tests of one seam at 2 samples/m: 513 samples a side, two tiles in a row.
constexpr float32 kSeamTileWorld = 256.0f;

// Two tiles of kSeamTileWorld at 2 samples/m with the seam rules and a flatten beside the seam between
// tiles (0, 0) and (1, 0), at `z`.
struct SeamEditTerrain
{
    TiledTerrainData* Tiled = nullptr;
    ECS::World World;
    ECS::EntityHandle Flatten;
    TerrainModifierSystem System;
};

void MakeSeamEditTerrain(TerrainService& svc, float32 z, SeamEditTerrain& out)
{
    const auto handle = CreateResidentTiledTerrain(svc, 2, 2.0f, 0.0f, 0.0f, kSeamTileWorld);
    out.Tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(out.Tiled, nullptr);
    RegisterModifierLifecycleEvents(out.World);
    CreateTiledTerrainEntity(out.World, handle, 2, kSeamTileWorld);
    CreateSeamRulesModifier(out.World);
    const float32 seamX = TileWorldOrigin(out.Tiled->Corner().Float32X(), 1, out.Tiled->Config.TileWorldSize);
    out.Flatten = CreateFlattenBesideSeam(out.World, seamX, z);
    out.System.Update(out.World, 1.0f / 60.0f);
}

// A region bake reaches as far as a rule row's border box into the tiles around an edit. A flatten
// whose footprint stops before a seam moves; the tile past the seam re-bakes the texels whose box
// and slope read the moved ground, and holds what a full bake of the moved state holds.
TEST(TerrainRegionBake, AnEditBesideASeamRebakesTheBorderOfTheTilePastIt)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    SeamEditTerrain edited;
    MakeSeamEditTerrain(svc, 200.0f, edited);
    ASSERT_FALSE(HasFatalFailure());
    const std::vector<uint8> before = Tile(edited.Tiled, 1, 0)->Splatmap;
    edited.World.GetComponentForWrite<Components::WorldTransform>(edited.Flatten)->Position.Z = 230.0f;
    edited.System.Update(edited.World, 1.0f / 60.0f);

    SeamEditTerrain reference;
    MakeSeamEditTerrain(svc, 230.0f, reference);
    ASSERT_FALSE(HasFatalFailure());

    const TerrainTileData* tile = Tile(edited.Tiled, 1, 0);
    const TerrainTileData* expected = Tile(reference.Tiled, 1, 0);
    ASSERT_EQ(tile->Splatmap.size(), expected->Splatmap.size());
    ASSERT_EQ(before.size(), expected->Splatmap.size());
    // The border columns of the tile past the seam: the box reach and the slope's sample.
    const uint32 border = 1u + SurfaceRuleBorderRadius(SurfacePageSpacingMeters(edited.Tiled->Config, 0u));
    std::size_t moved = 0;
    for (uint32 z = 0; z < tile->SplatmapHeight; ++z)
        for (uint32 x = 0; x <= border; ++x)
        {
            const std::size_t at = (static_cast<std::size_t>(z) * tile->SplatmapWidth + x) * 4u;
            ASSERT_TRUE(std::equal(&tile->Splatmap[at], &tile->Splatmap[at] + 4, &expected->Splatmap[at]))
                << "tile (1, 0) texel (" << x << ", " << z << ") was not re-baked after the edit beside the seam";
            if (!std::equal(&before[at], &before[at] + 4, &expected->Splatmap[at]))
                ++moved;
        }
    EXPECT_GT(moved, 0u) << "the edit changed no border texel of tile (1, 0): the test is vacuous";
}

// The splat of tile (0, 0) of a two-tile terrain after an edit of its global rules volume, and the
// window samples that bake composed. With `neighborFull` false, tile (1, 0) is not at full detail; with
// `neighborApplied` false, its heights are zero and do not hold the modifiers.
struct NeighborRingBake
{
    std::vector<uint8> Splat;
    uint64 ComposedSamples = 0;
};

NeighborRingBake BakeBesideANeighbor(TerrainService& svc, bool neighborFull, bool neighborApplied = true)
{
    const auto handle = CreateResidentTiledTerrain(svc, 2, 2.0f, 0.0f, 0.0f, kSeamTileWorld);
    TiledTerrainData* tiled = svc.GetTiledTerrainData(handle);
    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2, kSeamTileWorld);
    const ECS::EntityHandle rules = CreateSeamRulesModifier(world);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    if (!neighborFull)
        Tile(tiled, 1, 0)->LodState = TileLodState::Coarse;
    if (!neighborApplied)
    {
        // A tile that streamed in since the last bake: its heights do not hold the modifiers yet.
        TerrainTileData* neighbor = Tile(tiled, 1, 0);
        neighbor->ModifiersApplied = false;
        std::fill_n(neighbor->WritableHeightfield().GetMutableSamples(), neighbor->Heightfield().GetSampleCount(), 0.0f);
    }
    world.GetComponentForWrite<Components::TerrainModifierVolume>(rules)->Falloff = 9.0f;
    system.Update(world, 1.0f / 60.0f);
    return NeighborRingBake{Tile(tiled, 0, 0)->Splatmap, system.GetLastSplatBakeCountsForTests().ComposedSamples};
}

// A tile's rule window past a seam reads the neighbor tile's heights when the neighbor is resident and
// baked, and composes them when it is not: the splat is the same bytes either way.
TEST(TerrainRegionBake, ARuleWindowReadsAResidentNeighborAndComposesOneThatIsNot)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const NeighborRingBake read = BakeBesideANeighbor(svc, /*neighborFull*/ true);
    const NeighborRingBake composed = BakeBesideANeighbor(svc, /*neighborFull*/ false);
    EXPECT_EQ(read.ComposedSamples, 0u) << "the window composed a ring that a resident neighbor holds";
    EXPECT_GT(composed.ComposedSamples, 0u) << "the window read a neighbor that is not at full detail";
    ASSERT_EQ(read.Splat.size(), composed.Splat.size());
    EXPECT_TRUE(read.Splat == composed.Splat) << "the splat beside a read ring differs from the composed one";
}

// A neighbor whose heights do not hold the modifiers yet (a tile streamed in since the last bake) is
// composed, not read: the splat beside it is the splat beside a baked neighbor.
TEST(TerrainRegionBake, ARuleWindowComposesANeighborWhoseModifiersAreNotApplied)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const NeighborRingBake baked = BakeBesideANeighbor(svc, /*neighborFull*/ true);
    const NeighborRingBake unapplied = BakeBesideANeighbor(svc, /*neighborFull*/ true, /*neighborApplied*/ false);
    ASSERT_EQ(baked.Splat.size(), unapplied.Splat.size());
    EXPECT_TRUE(baked.Splat == unapplied.Splat) << "the window read the heights of a neighbor not baked yet";
}

// A store access on the lattice of `tiled` for its `plane` store.
std::shared_ptr<PageStreaming::PageStoreAccess> SurfaceAccess(const TiledTerrainData& tiled,
                                                              PageStreaming::PageFieldKind plane)
{
    return std::make_shared<PageStreaming::PageStoreAccess>(plane, MakeSurfaceStoreHeader(tiled.Config, plane, 0u));
}

// The height pages of a generated lattice, with the terrain's modifier overlay when it has one. A
// page equal to `*refused` is reported as not on hand.
SurfaceHeightPageFetch GeneratedHeightPages(const PageStreaming::GeneratedHeightPageProvider& provider,
                                            const TiledTerrainData& tiled,
                                            const std::optional<PageStreaming::PageAddress>* refused = nullptr)
{
    return [&provider, &tiled, refused](const PageStreaming::PageAddress& address, std::span<float32> samples) {
        if ((refused && *refused == address) || !provider.FillPage(address, samples))
            return false;
        if (tiled.PageOverlay)
            tiled.PageOverlay->ApplyToPage(address, samples);
        return true;
    };
}

// The level-0 pages whose first owned sample lies in tile (tx, tz): one tile's batch.
std::vector<PageStreaming::PageAddress> TilePageBatch(const TiledTerrainData& tiled, uint32 tx, uint32 tz)
{
    const uint32 interior = tiled.Config.TileConfig.HeightmapWidth - 1u;
    const PageStreaming::PageStoreLevel level0 = TileLatticeLevels(tiled).front();
    std::vector<PageStreaming::PageAddress> pages;
    for (uint32 pz = 0; pz < level0.PagesZ; ++pz)
        for (uint32 px = 0; px < level0.PagesX; ++px)
            if (std::min(px * PageStreaming::kPageOwnedSamples / interior, tiled.Config.TilesPerAxisX - 1u) == tx &&
                std::min(pz * PageStreaming::kPageOwnedSamples / interior, tiled.Config.TilesPerAxisZ - 1u) == tz)
                pages.push_back(PageStreaming::PageAddress{0, 0, px, pz});
    return pages;
}

std::vector<uint8> StoreSplatPage(const PageStreaming::PageStoreReader& reader, const PageStreaming::PageAddress& address)
{
    std::vector<uint8> samples(static_cast<std::size_t>(PageStreaming::kPageSampleCount) * 4u);
    EXPECT_TRUE(reader.ReadPageSamples(address, samples))
        << "level " << int(address.Level) << " page (" << address.X << ", " << address.Z << ")";
    return samples;
}

// A scratch folder for one test's stores, unique to this process, so two processes that run this suite at the same
// time do not share a folder. Declare it before anything that holds a store open: Windows cannot remove an open file.
struct ScopedStoreFolder : TestUtils::ScopedTempDir
{
    explicit ScopedStoreFolder(const char* name)
        : ScopedTempDir(TestUtils::MakeUniqueTempDirectory(std::string("ge-surface-pages-") + name))
    {
    }

    // The extended-length form also removes the files whose paths are longer than 260 characters.
    ~ScopedStoreFolder()
    {
        std::error_code ec;
        std::filesystem::remove_all(FileSystem::ExtendedLengthPath(Path()), ec);
    }
};

// The side of a tile of a SplatStoreTerrain that is one tile deep, at 1 sample a meter. Two such tiles hold 15 level-0
// surface pages, which fit in one job of the driver.
constexpr float32 kStoreTileWorld = 256.0f;
// The tiles in a row whose level-0 surface pages take two jobs of the driver (27 pages) and three jobs (39 pages).
constexpr uint32 kTwoJobTiles = 4u;
constexpr uint32 kThreeJobTiles = 6u;

// The tiles that a SplatStoreTerrain loads. The surface pages bake from the height pages and the modifiers, not from
// the tiles, so a test that reads no tile loads none.
enum class StoreTiles
{
    Full,
    None,
};

// A tiled terrain with the global surface rules baked, for the splat store tests.
struct SplatStoreTerrain
{
    ScopedTerrainService Scoped;
    TiledTerrainData* Tiled = nullptr;
    ECS::EntityHandle Entity;
    ECS::World World;
    TerrainModifierSystem System;
    ECS::EntityHandle Rules; // the global surface rules

    // `tilesX` by `tilesZ` tiles, made at `heightScale`. The tiles of a terrain one tile deep are kStoreTileWorld wide.
    // A deeper terrain has the tiles that the sizing plan gives it: kTiledTileWorld wide.
    explicit SplatStoreTerrain(uint32 tilesX = 2u, uint32 tilesZ = 1u, StoreTiles tiles = StoreTiles::Full,
                               float32 heightScale = kTiledHeightScale)
    {
        auto& svc = TerrainService::Get();
        const float32 tileWorld = tilesZ == 1u ? kStoreTileWorld : kTiledTileWorld;
        TiledTerrainConfig config{};
        config.Base = TerrainTests::GeneratedNoiseBase();
        config.WorldSizeX = static_cast<float32>(tilesX) * tileWorld;
        config.WorldSizeZ = static_cast<float32>(tilesZ) * tileWorld;
        config.HeightScale = heightScale;
        config.SamplesPerMeter = 1.0f;
        const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
        if (tiles == StoreTiles::Full)
            LoadEveryTileFull(svc, handle);
        Tiled = svc.GetTiledTerrainData(handle);
        RegisterModifierLifecycleEvents(World);
        Entity = CreateTiledTerrainEntity(World, handle, tilesX, tileWorld);
        Components::Terrain& terrain = *World.GetComponentForWrite<Components::Terrain>(Entity);
        terrain.SizeZ = Tiled->Config.WorldSizeZ;
        terrain.HeightScale = Tiled->Config.HeightScale;
        // A square set is deeper than the entity CreateTiledTerrainEntity makes: center the entity on the set again.
        *World.GetComponentForWrite<Components::WorldTransform>(Entity) =
            TerrainTests::TransformOfATerrainWithItsCornerAt(handle, terrain);
        Rules = CreateGlobalRulesModifier(World);
        System.Update(World, 1.0f / 60.0f);
    }

    // What the surface page bake reads now, at the height scale the terrain is made at. It reads no entity, so a
    // test can call it after the terrain entity is destroyed.
    std::shared_ptr<const TerrainSurfaceBakeInputs> SurfaceSnapshot(const TerrainColorGroundWrite& write = {}) const
    {
        return System.SnapshotSurfaceBake(*Tiled, Tiled->Config.HeightScale, write);
    }
};

// A region splat bake holds the rule heights of a tile only while that tile bakes: on one thread, a
// rules edit across two tiles holds one tile's window at a time, never both.
TEST(TerrainRegionBake, ARulesEditAcrossTilesHoldsOneTileWindowAtATime)
{
    SplatStoreTerrain terrain;
    const uint32 tileSamples = terrain.Tiled->Config.TileConfig.HeightmapWidth;
    terrain.World.GetComponentForWrite<Components::TerrainSurfaceRulesEffect>(terrain.Rules)->Rules[0].Conditions[0].Max =
        0.4f * kHeightScale;
    terrain.System.Update(terrain.World, 1.0f / 60.0f);

    const TerrainModifierSystem::SplatBakeCounts counts = terrain.System.GetLastSplatBakeCountsForTests();
    ASSERT_EQ(counts.Texels, 2ull * tileSamples * tileSamples) << "the rules edit did not re-bake both tiles' splat";
    EXPECT_EQ(counts.WindowPeak, 1u);
}

// A splat store is cold-baked coarsest level first and holds no level-0 page; tile batches then
// add level 0, which is the tile bake's splat, and every coarser level settles on the weights tent
// of level 0 whatever the tile order.
TEST(TerrainRegionBake, ASplatStoreBakesItsCoarseLevelsFirstAndSettlesOnTheTentOfLevel0)
{
    SplatStoreTerrain terrain(kTwoJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    ASSERT_TRUE(terrain.Tiled->ResidentSplatsBaked);
    TiledTerrainData& tiled = *terrain.Tiled;
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    JobSystem::WorkStealingThreadPool pool(4);
    TerrainSurfacePageBaker baker(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                  SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                  GeneratedHeightPages(provider, tiled), &pool);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    ASSERT_GE(levels.size(), 5u);
    constexpr uint32 kFirstCoarse = 3u;
    ScopedStoreFolder folder("coarse-first");
    const std::filesystem::path forward = folder.Path() / "forward.gepage";
    const std::filesystem::path backward = folder.Path() / "backward.gepage";
    ASSERT_EQ(baker.CreateStore(forward, 7u, kFirstCoarse), "");
    {
        PageStreaming::PageStoreReader cold;
        ASSERT_EQ(cold.Open(forward, PageStreaming::PageFieldKind::Splat), "");
        for (uint32 level = 0; level < levels.size(); ++level)
            for (uint32 pz = 0; pz < levels[level].PagesZ; ++pz)
                for (uint32 px = 0; px < levels[level].PagesX; ++px)
                {
                    const PageStreaming::PageAddress address{0, static_cast<uint8>(level), px, pz};
                    EXPECT_EQ(cold.Layout().FindPresent(address) != nullptr, level >= kFirstCoarse)
                        << "level " << level << " page (" << px << ", " << pz << ")";
                }
    }
    ASSERT_EQ(baker.CreateStore(backward, 7u, kFirstCoarse), "");
    for (uint32 tx = 0; tx < kTwoJobTiles; ++tx)
    {
        ASSERT_EQ(baker.BakePages(forward, TilePageBatch(tiled, tx, 0u)), "");
        ASSERT_EQ(baker.Finish(), "");
        ASSERT_EQ(baker.BakePages(backward, TilePageBatch(tiled, kTwoJobTiles - 1u - tx, 0u)), "");
        ASSERT_EQ(baker.Finish(), "");
    }

    // The settled pyramid: every level-0 page written, then every coarser page refiltered from it.
    const std::filesystem::path settled = folder.Path() / "settled.gepage";
    PageStreaming::PageStoreReader forwardStore;
    ASSERT_EQ(forwardStore.Open(forward, PageStreaming::PageFieldKind::Splat), "");
    {
        PageStreaming::PageStoreWriter writer;
        ASSERT_EQ(writer.Create(settled, PageStreaming::MakePageStoreLayout(
            MakeSurfaceStoreHeader(tiled.Config, PageStreaming::PageFieldKind::Splat, 7u))), "");
        PageStreaming::PageStorePatcher patcher(writer, nullptr);
        for (uint32 pz = 0; pz < levels[0].PagesZ; ++pz)
            for (uint32 px = 0; px < levels[0].PagesX; ++px)
            {
                const PageStreaming::PageAddress address{0, 0, px, pz};
                ASSERT_TRUE(patcher.WritePage(address, StoreSplatPage(forwardStore, address)));
            }
        ASSERT_TRUE(patcher.RefilterAncestors(
            std::array{PageStreaming::PageSampleRect{0u, 0u, levels[0].SamplesX - 1u, levels[0].SamplesZ - 1u}}));
        ASSERT_EQ(writer.Finish(), "");
    }
    PageStreaming::PageStoreReader backwardStore;
    PageStreaming::PageStoreReader settledStore;
    ASSERT_EQ(backwardStore.Open(backward, PageStreaming::PageFieldKind::Splat), "");
    ASSERT_EQ(settledStore.Open(settled, PageStreaming::PageFieldKind::Splat), "");
    SplatPageComparison comparison;
    for (uint32 level = 0; level < levels.size(); ++level)
        for (uint32 pz = 0; pz < levels[level].PagesZ; ++pz)
            for (uint32 px = 0; px < levels[level].PagesX; ++px)
            {
                const PageStreaming::PageAddress address{0, static_cast<uint8>(level), px, pz};
                const std::vector<uint8> page = StoreSplatPage(forwardStore, address);
                ASSERT_EQ(page, StoreSplatPage(settledStore, address))
                    << "level " << level << " page (" << px << ", " << pz << ") is not the tent of level 0";
                ASSERT_EQ(page, StoreSplatPage(backwardStore, address))
                    << "level " << level << " page (" << px << ", " << pz << ") depends on the tile order";
                if (level == 0u)
                    ExpectSplatPageMatchesTiles(tiled, px, pz, page, comparison);
                if (HasFatalFailure())
                    return;
            }
    EXPECT_GE(comparison.Compared, Level0SampleCount(tiled));
    EXPECT_GT(comparison.Weighted, 1000u) << "the rules never reached a compared texel";
}

// The height pages of `provider` with height page `neighbor` made from the edge of height page
// `own`: each of its samples is the nearest sample that `own` stores, as a page bake clamps them.
SurfaceHeightPageFetch EdgeExtendedHeightPages(const PageStreaming::GeneratedHeightPageProvider& provider,
                                               const TiledTerrainData& tiled, PageStreaming::PageAddress neighbor,
                                               PageStreaming::PageAddress own)
{
    const SurfaceHeightPageFetch pages = GeneratedHeightPages(provider, tiled);
    return [pages, neighbor, own](const PageStreaming::PageAddress& address, std::span<float32> samples) {
        if (address != neighbor)
            return pages(address, samples);
        std::vector<float32> owned(PageStreaming::kPageSampleCount);
        if (!pages(own, owned))
            return false;
        constexpr int64 kStride = PageStreaming::kPageStrideSamples;
        const auto first = [](uint32 page) {
            return static_cast<int64>(page) * PageStreaming::kPageOwnedSamples - PageStreaming::kPageApronSamples;
        };
        for (int64 row = 0; row < kStride; ++row)
            for (int64 column = 0; column < kStride; ++column)
            {
                const int64 x = std::clamp(first(neighbor.X) + column, first(own.X), first(own.X) + kStride - 1);
                const int64 z = std::clamp(first(neighbor.Z) + row, first(own.Z), first(own.Z) + kStride - 1);
                samples[static_cast<std::size_t>(row * kStride + column)] =
                    owned[static_cast<std::size_t>((z - first(own.Z)) * kStride + x - first(own.X))];
            }
        return true;
    };
}

// The stored bytes of page `address` of the store at `file`.
std::vector<uint8> StoredPageBytes(const std::filesystem::path& file, PageStreaming::PageFieldKind plane,
                                   const PageStreaming::PageAddress& address)
{
    PageStreaming::PageStoreReader store;
    EXPECT_EQ(store.Open(file, plane), "");
    ByteBuffer bytes;
    EXPECT_TRUE(store.ReadPageBytes(address, bytes));
    return std::vector<uint8>(bytes.begin(), bytes.end());
}

// A page at a tile boundary reads the edge rows of its neighbor height page. With the neighbor on
// hand, its apron is the tile bake's. Without it, the apron takes the nearest heights of the page's
// own height page. Without its own height page, the page is not baked and the bake says so.
TEST(TerrainRegionBake, ASurfacePageReadsItsNeighborsHeightsForItsApronAndClampsItWhenTheyAreAbsent)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    ASSERT_TRUE(terrain.Tiled->ResidentSplatsBaked);
    TiledTerrainData& tiled = *terrain.Tiled;

    // Page 2 owns samples 256 to 383, tile 1's first; its apron column is sample 255, whose
    // slope reads sample 254 of height page 1.
    const uint32 interior = tiled.Config.TileConfig.HeightmapWidth - 1u;
    const PageStreaming::PageAddress boundary{0, 0, interior / PageStreaming::kPageOwnedSamples, 0};
    ASSERT_EQ(boundary.X * PageStreaming::kPageOwnedSamples, interior);
    const PageStreaming::PageAddress neighbor{0, 0, boundary.X - 1u, 0};
    std::optional<PageStreaming::PageAddress> refused = neighbor;
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    ScopedStoreFolder folder("apron");
    const PageStreaming::PageAddress batch[] = {boundary};

    // The normal reads the slope at its apron: the clamped apron is the bake over edge-extended heights.
    const PageStreaming::PageFieldKind normal = PageStreaming::PageFieldKind::Normal;
    TerrainSurfacePageBaker refusedNormal(terrain.SurfaceSnapshot(), normal,
                                          SurfaceAccess(tiled, normal),
                                          GeneratedHeightPages(provider, tiled, &refused), nullptr);
    TerrainSurfacePageBaker extendedNormal(terrain.SurfaceSnapshot(), normal,
                                           SurfaceAccess(tiled, normal),
                                           EdgeExtendedHeightPages(provider, tiled, neighbor, boundary), nullptr);
    TerrainSurfacePageBaker wholeNormal(terrain.SurfaceSnapshot(), normal,
                                        SurfaceAccess(tiled, normal), GeneratedHeightPages(provider, tiled), nullptr);
    const std::filesystem::path refusedFile = folder.Path() / "refused.gepage";
    const std::filesystem::path extendedFile = folder.Path() / "extended.gepage";
    const std::filesystem::path wholeFile = folder.Path() / "whole.gepage";
    for (const auto& [baker, file] : {std::pair{&refusedNormal, &refusedFile}, std::pair{&extendedNormal, &extendedFile},
                                      std::pair{&wholeNormal, &wholeFile}})
    {
        ASSERT_EQ(baker->CreateStore(*file, 7u, 3u), "");
        ASSERT_EQ(baker->BakePages(*file, batch), "") << "an absent neighbor clamps the apron";
        ASSERT_EQ(baker->Finish(), "");
    }
    const std::vector<uint8> clamped = StoredPageBytes(refusedFile, normal, boundary);
    EXPECT_EQ(clamped, StoredPageBytes(extendedFile, normal, boundary)) << "the apron is not the clamped heights'";
    EXPECT_NE(clamped, StoredPageBytes(wholeFile, normal, boundary)) << "the neighbor's heights never reached the apron";

    // With the neighbor on hand, the splat apron is the tile bake's.
    TerrainSurfacePageBaker baker(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                  SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                  GeneratedHeightPages(provider, tiled, &refused), nullptr);
    const std::filesystem::path file = folder.Path() / "splat.gepage";
    ASSERT_EQ(baker.CreateStore(file, 7u, 3u), "");
    refused.reset();
    ASSERT_EQ(baker.BakePages(file, batch), "");
    ASSERT_EQ(baker.Finish(), "");
    {
        PageStreaming::PageStoreReader store;
        ASSERT_EQ(store.Open(file, PageStreaming::PageFieldKind::Splat), "");
        SplatPageComparison comparison;
        ExpectSplatPageMatchesTiles(tiled, boundary.X, boundary.Z, StoreSplatPage(store, boundary), comparison);
        EXPECT_GT(comparison.Compared, 16000u);
    }

    // Without its own height page, the page is not baked and the bake names it.
    refused = boundary;
    const PageStreaming::PageAddress unbaked[] = {PageStreaming::PageAddress{0, 0, boundary.X, 1u}, boundary};
    const std::string reason = baker.BakePages(file, unbaked);
    EXPECT_NE(reason.find("level 0 page (" + std::to_string(boundary.X) + ", 0) is not on hand"), std::string::npos)
        << reason;
}

// The tile bake's normal map of every tile, as two bytes a texel the way a normal page stores them.
std::vector<std::vector<uint8>> TileNormalBytes(TiledTerrainData& tiled)
{
    std::vector<std::vector<uint8>> tiles;
    for (uint32 tz = 0; tz < tiled.Config.TilesPerAxisZ; ++tz)
        for (uint32 tx = 0; tx < tiled.Config.TilesPerAxisX; ++tx)
        {
            const TerrainTileData* tile = Tile(&tiled, static_cast<int32>(tx), static_cast<int32>(tz));
            std::vector<uint8> halves;
            uint32 width = 0;
            uint32 height = 0;
            GenerateNormalmapFromHeightfield(tile->Heightfield(), tiled.Config.TileWorldSize, tiled.Config.TileWorldSize,
                                             tiled.Config.HeightScale, halves, width, height);
            std::vector<uint8> bytes(static_cast<std::size_t>(width) * height * 2u);
            const auto* half = reinterpret_cast<const uint16*>(halves.data());
            for (std::size_t t = 0; t < static_cast<std::size_t>(width) * height; ++t)
            {
                // The tile map stores the slope; a page stores the unit normal's x and z.
                const float32 slopeX = Mathematics::HalfToFloat(half[t * 2u]);
                const float32 slopeZ = Mathematics::HalfToFloat(half[t * 2u + 1u]);
                const float32 length = std::sqrt(slopeX * slopeX + 1.0f + slopeZ * slopeZ);
                PageStreaming::EncodeNormalSample(Mathematics::Vector3(-slopeX / length, 1.0f / length, -slopeZ / length),
                                                  &bytes[t * 2u]);
            }
            tiles.push_back(std::move(bytes));
        }
    return tiles;
}

// The stride bytes of the level-1 and level-2 pages (0, 0) of a normal store made from level 3 up, after
// `batches` bake in order; empty for a page the store does not hold.
std::vector<std::vector<uint8>> BakeNormalBatches(SplatStoreTerrain& terrain, const std::filesystem::path& file,
                                                 std::span<const std::vector<PageStreaming::PageAddress>> batches)
{
    TiledTerrainData& tiled = *terrain.Tiled;
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    JobSystem::WorkStealingThreadPool pool(4);
    TerrainSurfacePageBaker baker(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Normal,
                                  SurfaceAccess(tiled, PageStreaming::PageFieldKind::Normal),
                                  GeneratedHeightPages(provider, tiled), &pool);
    EXPECT_EQ(baker.CreateStore(file, 7u, 3u), "");
    for (const std::vector<PageStreaming::PageAddress>& batch : batches)
        EXPECT_EQ(baker.BakePages(file, batch), "");
    EXPECT_EQ(baker.Finish(), "");
    PageStreaming::PageStoreReader reader;
    EXPECT_EQ(reader.Open(file, PageStreaming::PageFieldKind::Normal), "");
    const uint32 stride = PageStreaming::PageStrideTexels(PageStreaming::PageFieldFormat::Bc5);
    std::vector<std::vector<uint8>> pages;
    for (const PageStreaming::PageAddress page : {PageStreaming::PageAddress{0, 1, 0, 0}, PageStreaming::PageAddress{0, 2, 0, 0}})
    {
        std::vector<uint8>& bytes = pages.emplace_back(static_cast<std::size_t>(stride) * stride * 2u);
        if (!reader.ReadPageSamples(page, bytes))
            bytes.clear();
    }
    return pages;
}

// A wanted coarse page bakes at its own spacing before its finer pages. When they land, the page holds the
// bytes of the finer pages baked first: a texel is the filter where every finer page it reads is present,
// else the bake of its own level. On a noise relief the direct texels differ from the filtered ones.
TEST(TerrainRegionBake, ACoarsePageBakedBeforeItsFinerPagesHoldsTheBytesOfTheFinerPagesBakedFirst)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    const std::vector<PageStreaming::PageAddress> coarse{{0, 1, 0, 0}};
    const std::vector<PageStreaming::PageAddress> finer{{0, 0, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}, {0, 0, 1, 1}};
    ScopedStoreFolder folder("coarse-direct");
    const std::vector<std::vector<PageStreaming::PageAddress>> coarseFirst{coarse, finer};
    const std::vector<std::vector<PageStreaming::PageAddress>> finerOnly{finer};
    const std::vector<std::vector<PageStreaming::PageAddress>> coarseOnly{coarse};
    const auto first = BakeNormalBatches(terrain, folder.Path() / "coarse-first.gepage", coarseFirst);
    const auto settled = BakeNormalBatches(terrain, folder.Path() / "finer-only.gepage", finerOnly);
    const auto direct = BakeNormalBatches(terrain, folder.Path() / "coarse-only.gepage", coarseOnly);
    const std::vector<std::vector<PageStreaming::PageAddress>> level2Only{{{0, 2, 0, 0}}};
    const auto level2 = BakeNormalBatches(terrain, folder.Path() / "level2-only.gepage", level2Only);
    ASSERT_FALSE(first[0].empty() || first[1].empty() || direct[0].empty() || level2[1].empty());
    EXPECT_EQ(first[0], settled[0]) << "the level-1 page depends on the bake order";
    EXPECT_EQ(first[1], settled[1]) << "the level-2 page depends on the bake order";
    // The landed finer pages patch the texels whose taps they hold; the apron past them stays direct.
    std::size_t kept = 0;
    std::size_t patched = 0;
    for (std::size_t texel = 0; texel < direct[0].size(); texel += 2u)
        (std::equal(&direct[0][texel], &direct[0][texel] + 2, &first[0][texel]) ? kept : patched) += 1u;
    EXPECT_GT(patched, 0u) << "the direct level-1 page is the filter of finer pages that no bake wrote";
    EXPECT_GT(kept, 0u) << "a texel whose finer taps are absent lost its direct bake";
    EXPECT_NE(direct[1], level2[1]) << "a level-2 page over a present level-1 page is not its filter there";
}

// A Normal store's level-0 pages are the tile bake's normal map. Its samples cache holds the
// unencoded samples within one step of the tile map (the tile map holds half floats); the Bc5 pages
// decode within kBc5Error of the tile map. Deleting the store deletes its cache.
TEST(TerrainRegionBake, ANormalStoresLevel0PagesAreTheTileNormalMapWithinTheBc5Error)
{
    // The stated bound for this terrain's smooth slopes: BC5 keeps 8 levels a block per channel.
    constexpr int32 kBc5Error = 8;
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    JobSystem::WorkStealingThreadPool pool(4);
    TerrainSurfacePageBaker baker(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Normal,
                           SurfaceAccess(tiled, PageStreaming::PageFieldKind::Normal),
                           GeneratedHeightPages(provider, tiled), &pool);
    ScopedStoreFolder folder("normal");
    const std::filesystem::path file = folder.Path() / "normal.gepage";
    ASSERT_EQ(baker.CreateStore(file, 7u, 3u), "");
    for (uint32 tx = 0; tx < tiled.Config.TilesPerAxisX; ++tx)
        ASSERT_EQ(baker.BakePages(file, TilePageBatch(tiled, tx, 0u)), "");
    ASSERT_EQ(baker.Finish(), "");

    PageStreaming::PageStoreReader store;
    PageStreaming::PageStoreReader cache;
    ASSERT_EQ(store.Open(file, PageStreaming::PageFieldKind::Normal), "");
    ASSERT_EQ(cache.Open(SurfaceSamplesCachePath(file), PageStreaming::PageFieldKind::NormalSamples), "");
    const std::vector<std::vector<uint8>> tileNormals = TileNormalBytes(tiled);
    const uint32 interior = tiled.Config.TileConfig.HeightmapWidth - 1u;
    const uint32 tileWidth = tiled.Config.TileConfig.HeightmapWidth;
    const uint32 stride = PageStreaming::PageStrideTexels(PageStreaming::PageFieldFormat::Bc5);
    const int64 apron = (stride - PageStreaming::kPageOwnedSamples) / 2u;
    const PageStreaming::PageStoreLevel level0 = TileLatticeLevels(tiled).front();
    std::vector<uint8> stored(static_cast<std::size_t>(stride) * stride * 2u);
    // The cache holds the byte-format stride, the center of the Bc5 stride.
    const uint32 cacheStride = PageStreaming::PageStrideTexels(PageStreaming::PageFieldFormat::Rg8);
    const uint32 cacheInset = (stride - cacheStride) / 2u;
    std::vector<uint8> samples(static_cast<std::size_t>(cacheStride) * cacheStride * 2u);
    std::size_t compared = 0;
    int32 worstBc5 = 0;
    for (uint32 pz = 0; pz < level0.PagesZ; ++pz)
        for (uint32 px = 0; px < level0.PagesX; ++px)
        {
            const PageStreaming::PageAddress address{0, 0, px, pz};
            ASSERT_TRUE(store.ReadPageSamples(address, stored));
            ASSERT_TRUE(cache.ReadPageSamples(address, samples));
            for (uint32 j = 0; j < stride; ++j)
                for (uint32 i = 0; i < stride; ++i)
                {
                    const int64 sx = static_cast<int64>(px) * PageStreaming::kPageOwnedSamples + i - apron;
                    const int64 sz = static_cast<int64>(pz) * PageStreaming::kPageOwnedSamples + j - apron;
                    if (sx < 0 || sz < 0 || sx >= level0.SamplesX || sz >= level0.SamplesZ)
                        continue;
                    const uint32 gx = static_cast<uint32>(sx);
                    const uint32 gz = static_cast<uint32>(sz);
                    // A tile clamps its difference at its edges (#5027); the page reads across them.
                    if (gx % interior == 0u || gz % interior == 0u)
                        continue;
                    const uint32 tx = gx / interior;
                    const uint32 tz = gz / interior;
                    const uint8* expected =
                        &tileNormals[tz * tiled.Config.TilesPerAxisX + tx]
                                    [(static_cast<std::size_t>(gz - tz * interior) * tileWidth + (gx - tx * interior)) * 2u];
                    const uint8* bc5 = &stored[(static_cast<std::size_t>(j) * stride + i) * 2u];
                    for (uint32 c = 0; c < 2u; ++c)
                        worstBc5 = std::max(worstBc5, std::abs(int32(bc5[c]) - int32(expected[c])));
                    ++compared;
                    if (i < cacheInset || j < cacheInset || i - cacheInset >= cacheStride || j - cacheInset >= cacheStride)
                        continue;
                    const uint8* unencoded =
                        &samples[(static_cast<std::size_t>(j - cacheInset) * cacheStride + (i - cacheInset)) * 2u];
                    for (uint32 c = 0; c < 2u; ++c)
                        ASSERT_LE(std::abs(int32(unencoded[c]) - int32(expected[c])), 1)
                            << "page (" << px << ", " << pz << ") stride texel (" << i << ", " << j << ")";
                }
        }
    EXPECT_GE(compared, Level0SampleCount(tiled));
    EXPECT_LE(worstBc5, kBc5Error);

    EXPECT_TRUE(RemoveSurfaceStore(file));
    EXPECT_FALSE(std::filesystem::exists(file));
    EXPECT_FALSE(std::filesystem::exists(SurfaceSamplesCachePath(file)));
}

// A Normal store and its samples cache stay a pair: a patch whose samples cache fails to publish, while the
// store wrote no byte over its old bytes, keeps neither, never the store alone.
TEST(TerrainRegionBake, AFailedPatchNeverKeepsANormalStoreWithoutItsSamplesCache)
{
    SplatStoreTerrain terrain;
    TiledTerrainData& tiled = *terrain.Tiled;
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    ScopedStoreFolder folder("unpaired");
    std::optional<PageStreaming::PageAddress> refused;
    const PageStreaming::PageFieldKind normal = PageStreaming::PageFieldKind::Normal;
    TerrainSurfacePageBaker baker(terrain.SurfaceSnapshot(), normal, SurfaceAccess(tiled, normal),
                                  GeneratedHeightPages(provider, tiled, &refused), nullptr);
    const std::filesystem::path file = folder.Path() / "normal.gepage";
    const std::filesystem::path samples = SurfaceSamplesCachePath(file);
    ASSERT_EQ(baker.CreateStore(file, 7u, 3u), "");

    // The patch opens and bakes no page, so the store keeps its old bytes.
    const PageStreaming::PageAddress page{0, 0, 0, 0};
    refused = page;
    EXPECT_NE(baker.BakePages(file, std::span(&page, 1u)), "");
    // A folder at the samples cache's path makes the publish of the cache fail.
    ASSERT_TRUE(std::filesystem::create_directory(samples));
    EXPECT_NE(baker.Finish(), "");

    EXPECT_FALSE(std::filesystem::exists(file)) << "the Normal store was kept without its samples cache";
    EXPECT_FALSE(std::filesystem::exists(samples));
}

std::vector<char> StoreFileBytes(const std::filesystem::path& file)
{
    std::ifstream in(FileSystem::ExtendedLengthPath(file), std::ios::binary);
    return std::vector<char>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A Normal patch that fails before it writes over a byte puts the store and its samples cache back as they were.
TEST(TerrainRegionBake, AFailedPatchPutsBackANormalStoreAndItsSamplesCacheWhole)
{
    SplatStoreTerrain terrain;
    TiledTerrainData& tiled = *terrain.Tiled;
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    ScopedStoreFolder folder("paired");
    const PageStreaming::PageFieldKind normal = PageStreaming::PageFieldKind::Normal;
    TerrainSurfacePageBaker baker(terrain.SurfaceSnapshot(), normal, SurfaceAccess(tiled, normal),
                                  GeneratedHeightPages(provider, tiled), nullptr);
    const std::filesystem::path file = folder.Path() / "normal.gepage";
    const std::filesystem::path samples = SurfaceSamplesCachePath(file);
    ASSERT_EQ(baker.CreateStore(file, 7u, 3u), "");
    const std::vector<char> storeBefore = StoreFileBytes(file);
    const std::vector<char> samplesBefore = StoreFileBytes(samples);

    // A read-only samples cache moves aside but does not open for writing: the patch fails after both files moved.
    constexpr std::filesystem::perms kWrite =
        std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write;
    std::error_code ec;
    std::filesystem::permissions(samples, kWrite, std::filesystem::perm_options::remove, ec);
    ASSERT_FALSE(ec) << ec.message();
    const PageStreaming::PageAddress page{0, 0, 0, 0};
    EXPECT_NE(baker.BakePages(file, std::span(&page, 1u)), "");
    std::filesystem::permissions(samples, std::filesystem::perms::owner_write, std::filesystem::perm_options::add, ec);

    EXPECT_EQ(StoreFileBytes(file), storeBefore) << "the Normal store is not back byte for byte";
    EXPECT_EQ(StoreFileBytes(samples), samplesBefore) << "the samples cache is not back byte for byte";
}

// A failed patch puts back a Normal store whose path the system opens in the plain form and whose samples cache has a
// path of more than 260 characters: the two stay a pair.
TEST(TerrainRegionBake, AFailedPatchPutsBackANormalStoreWhoseSamplesCachePathIsLongerThan260Characters)
{
    SplatStoreTerrain terrain;
    TiledTerrainData& tiled = *terrain.Tiled;
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    ScopedStoreFolder folder("paired-long");
    const PageStreaming::PageFieldKind normal = PageStreaming::PageFieldKind::Normal;
    TerrainSurfacePageBaker baker(terrain.SurfaceSnapshot(), normal, SurfaceAccess(tiled, normal),
                                  GeneratedHeightPages(provider, tiled), nullptr);
    constexpr std::string_view kStoreName = "normal.gepage";
    constexpr std::size_t kStorePathLength = 255;
    const std::filesystem::path file =
        TestUtils::FolderOfLength(folder.Path(), kStorePathLength - kStoreName.size() - 1u) / kStoreName;
    const std::filesystem::path samples = SurfaceSamplesCachePath(file);
    ASSERT_GT(samples.native().size(), 260u);
    ASSERT_EQ(baker.CreateStore(file, 7u, 3u), "");
    const std::vector<char> storeBefore = StoreFileBytes(file);
    const std::vector<char> samplesBefore = StoreFileBytes(samples);
    ASSERT_FALSE(samplesBefore.empty());

    // A read-only samples cache moves aside but does not open for writing: the patch fails after both files moved.
    constexpr std::filesystem::perms kWrite =
        std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write;
    std::error_code ec;
    std::filesystem::permissions(FileSystem::ExtendedLengthPath(samples), kWrite, std::filesystem::perm_options::remove,
                                 ec);
    ASSERT_FALSE(ec) << ec.message();
    const PageStreaming::PageAddress page{0, 0, 0, 0};
    EXPECT_NE(baker.BakePages(file, std::span(&page, 1u)), "");
    std::filesystem::permissions(FileSystem::ExtendedLengthPath(samples), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add, ec);

    EXPECT_EQ(StoreFileBytes(file), storeBefore) << "the Normal store is not back byte for byte";
    EXPECT_EQ(StoreFileBytes(samples), samplesBefore) << "the samples cache is not back byte for byte";
}

// A GrassControl store's level-0 pages are the tile bake's grass control field (a terrain this size
// has one unified field), within one step: the page places a texel from its tile's origin.
TEST(TerrainRegionBake, AGrassControlStoresLevel0PagesAreTheTileGrassField)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    // A grass region across the seam of tiles 0 and 1.
    const ECS::EntityHandle region = terrain.World.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Circle;
    volume.Radius = 90.0f;
    volume.Falloff = 25.0f;
    terrain.World.AddComponentImmediate<Components::TerrainModifierVolume>(region, volume);
    Components::TerrainGrassEffect grass{};
    grass.HeightScale = 0.3f;
    grass.DensityScale = 0.5f;
    terrain.World.AddComponentImmediate<Components::TerrainGrassEffect>(region, grass);
    Components::WorldTransform transform{};
    transform.Position.X = tiled.Corner().Float32X() + tiled.Config.TileWorldSize;
    transform.Position.Z = tiled.Corner().Float32Z() + 125.0f;
    terrain.World.AddComponentImmediate<Components::WorldTransform>(region, transform);
    // The grass compose runs as a job: each update swaps in the one before.
    for (int32 settle = 0; settle < 3; ++settle)
    {
        terrain.World.SwapLifecycleEvents();
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        terrain.System.WaitForGrassComposeForTests();
    }

    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    JobSystem::WorkStealingThreadPool pool(4);
    TerrainSurfacePageBaker baker(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::GrassControl,
                           SurfaceAccess(tiled, PageStreaming::PageFieldKind::GrassControl),
                           GeneratedHeightPages(provider, tiled), &pool);
    ScopedStoreFolder folder("grass");
    const std::filesystem::path file = folder.Path() / "grass.gepage";
    ASSERT_EQ(baker.CreateStore(file, 7u, 3u), "");
    for (uint32 tx = 0; tx < tiled.Config.TilesPerAxisX; ++tx)
        ASSERT_EQ(baker.BakePages(file, TilePageBatch(tiled, tx, 0u)), "");
    ASSERT_EQ(baker.Finish(), "");

    PageStreaming::PageStoreReader store;
    ASSERT_EQ(store.Open(file, PageStreaming::PageFieldKind::GrassControl), "");
    constexpr uint32 kStride = PageStreaming::kPageStrideSamples;
    const PageStreaming::PageStoreLevel level0 = TileLatticeLevels(tiled).front();
    const TerrainGrassField& field = tiled.GrassUnifiedField;
    ASSERT_EQ(field.Width, level0.SamplesX);
    ASSERT_EQ(field.Height, level0.SamplesZ);
    std::vector<uint8> page(static_cast<std::size_t>(PageStreaming::kPageSampleCount) * 2u);
    std::size_t compared = 0;
    std::size_t shaped = 0;
    for (uint32 pz = 0; pz < level0.PagesZ; ++pz)
        for (uint32 px = 0; px < level0.PagesX; ++px)
        {
            ASSERT_TRUE(store.ReadPageSamples(PageStreaming::PageAddress{0, 0, px, pz}, page));
            for (uint32 j = 0; j < kStride; ++j)
                for (uint32 i = 0; i < kStride; ++i)
                {
                    const int64 sx = static_cast<int64>(px) * PageStreaming::kPageOwnedSamples + i - 1;
                    const int64 sz = static_cast<int64>(pz) * PageStreaming::kPageOwnedSamples + j - 1;
                    if (sx < 0 || sz < 0 || sx >= level0.SamplesX || sz >= level0.SamplesZ)
                        continue;
                    const uint32 gx = static_cast<uint32>(sx);
                    const uint32 gz = static_cast<uint32>(sz);
                    const std::size_t at = (static_cast<std::size_t>(gz) * field.Width + gx) * 2u;
                    const uint8* paged = &page[(static_cast<std::size_t>(j) * kStride + i) * 2u];
                    for (uint32 c = 0; c < 2u; ++c)
                    {
                        const int32 expected = field.Pixels.empty() ? 255 : field.Pixels[at + c];
                        ASSERT_LE(std::abs(int32(paged[c]) - expected), 1)
                            << "page (" << px << ", " << pz << ") stride texel (" << i << ", " << j
                            << ") channel " << c;
                    }
                    ++compared;
                    if (paged[1] < 200u)
                        ++shaped;
                }
        }
    EXPECT_GE(compared, Level0SampleCount(tiled));
    EXPECT_GT(shaped, 10000u) << "the grass region never reached a compared texel";
}

// A Color store's level-0 pages are the tile bake's color map (a terrain this size has one unified
// map), within two steps: the page samples the grass control on its own lattice. Tile seams are skipped.
TEST(TerrainRegionBake, AColorStoresLevel0PagesAreTheTileColorMap)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    // The grass's ground write reads the splat; a grass region and a color volume cross the tile seam.
    Components::TerrainGrass terrainGrass{};
    terrainGrass.GroundDarkening = 0.6f;
    terrain.World.AddComponentImmediate<Components::TerrainGrass>(terrain.Entity, terrainGrass);
    const ECS::EntityHandle region = terrain.World.CreateEntity();
    Components::TerrainModifierVolume circle{};
    circle.Shape = Components::TerrainVolumeShape::Circle;
    circle.Radius = 60.0f;
    circle.Falloff = 15.0f;
    terrain.World.AddComponentImmediate<Components::TerrainModifierVolume>(region, circle);
    Components::TerrainGrassEffect grass{};
    grass.DensityScale = 0.4f;
    terrain.World.AddComponentImmediate<Components::TerrainGrassEffect>(region, grass);
    Components::WorldTransform regionAt{};
    regionAt.Position.X = tiled.Corner().Float32X() + tiled.Config.TileWorldSize;
    regionAt.Position.Z = tiled.Corner().Float32Z() + 75.0f;
    terrain.World.AddComponentImmediate<Components::WorldTransform>(region, regionAt);
    const ECS::EntityHandle paintVolume = terrain.World.CreateEntity();
    Components::TerrainModifierVolume rectangle{};
    rectangle.Shape = Components::TerrainVolumeShape::Rectangle;
    rectangle.RectHalfX = 100.0f;
    rectangle.RectHalfZ = 35.0f;
    rectangle.Falloff = 20.0f;
    terrain.World.AddComponentImmediate<Components::TerrainModifierVolume>(paintVolume, rectangle);
    Components::TerrainColorEffect color{};
    color.Color.r = 0.8f;
    color.Color.g = 0.3f;
    color.Color.b = 0.1f;
    color.Strength = 0.7f;
    terrain.World.AddComponentImmediate<Components::TerrainColorEffect>(paintVolume, color);
    Components::WorldTransform paintedAt{};
    paintedAt.Position.X = tiled.Corner().Float32X() + tiled.Config.TileWorldSize;
    paintedAt.Position.Z = tiled.Corner().Float32Z() + 190.0f;
    terrain.World.AddComponentImmediate<Components::WorldTransform>(paintVolume, paintedAt);
    // The grass compose runs as a job and the color map follows the field it lands.
    for (int32 settle = 0; settle < 4; ++settle)
    {
        terrain.World.SwapLifecycleEvents();
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        terrain.System.WaitForGrassComposeForTests();
    }
    const TerrainColorMap& map = tiled.ColorUnifiedMap;
    const PageStreaming::PageStoreLevel level0 = TileLatticeLevels(tiled).front();
    ASSERT_TRUE(map.IsActive());
    ASSERT_EQ(map.Width, level0.SamplesX);
    ASSERT_EQ(map.Height, level0.SamplesZ);

    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    JobSystem::WorkStealingThreadPool pool(4);
    TerrainSurfacePageBaker baker(
        terrain.SurfaceSnapshot(TerrainColorMapBaker::ResolveGroundWrite(terrain.World, terrain.Entity)),
        PageStreaming::PageFieldKind::Color, SurfaceAccess(tiled, PageStreaming::PageFieldKind::Color),
        GeneratedHeightPages(provider, tiled), &pool);
    ScopedStoreFolder folder("color");
    const std::filesystem::path file = folder.Path() / "color.gepage";
    ASSERT_EQ(baker.CreateStore(file, 7u, 3u), "");
    for (uint32 tx = 0; tx < tiled.Config.TilesPerAxisX; ++tx)
        ASSERT_EQ(baker.BakePages(file, TilePageBatch(tiled, tx, 0u)), "");
    ASSERT_EQ(baker.Finish(), "");

    PageStreaming::PageStoreReader store;
    ASSERT_EQ(store.Open(file, PageStreaming::PageFieldKind::Color), "");
    constexpr uint32 kStride = PageStreaming::kPageStrideSamples;
    const uint32 interior = tiled.Config.TileConfig.HeightmapWidth - 1u;
    std::vector<uint8> page(static_cast<std::size_t>(PageStreaming::kPageSampleCount) * 4u);
    std::size_t compared = 0;
    std::size_t darkened = 0;
    std::size_t painted = 0;
    for (uint32 pz = 0; pz < level0.PagesZ; ++pz)
        for (uint32 px = 0; px < level0.PagesX; ++px)
        {
            ASSERT_TRUE(store.ReadPageSamples(PageStreaming::PageAddress{0, 0, px, pz}, page));
            for (uint32 j = 0; j < kStride; ++j)
                for (uint32 i = 0; i < kStride; ++i)
                {
                    const int64 sx = static_cast<int64>(px) * PageStreaming::kPageOwnedSamples + i - 1;
                    const int64 sz = static_cast<int64>(pz) * PageStreaming::kPageOwnedSamples + j - 1;
                    if (sx < 0 || sz < 0 || sx >= level0.SamplesX || sz >= level0.SamplesZ)
                        continue;
                    const uint32 gx = static_cast<uint32>(sx);
                    const uint32 gz = static_cast<uint32>(sz);
                    if ((gx > 0u && gx % interior == 0u) || (gz > 0u && gz % interior == 0u))
                        continue;
                    const uint8* expected = &map.Pixels[(static_cast<std::size_t>(gz) * map.Width + gx) * 4u];
                    const uint8* paged = &page[(static_cast<std::size_t>(j) * kStride + i) * 4u];
                    for (uint32 c = 0; c < 4u; ++c)
                        ASSERT_LE(std::abs(int32(paged[c]) - int32(expected[c])), 2)
                            << "page (" << px << ", " << pz << ") stride texel (" << i << ", " << j
                            << ") channel " << c;
                    ++compared;
                    // The color volume starts 135 m in: below that only the ground write writes.
                    darkened += gz < 125u && paged[3] > 0u ? 1u : 0u;
                    painted += paged[0] > paged[1] + 20u ? 1u : 0u;
                }
        }
    EXPECT_GE(compared, Level0SampleCount(tiled));
    EXPECT_GT(darkened, 1000u) << "the ground write never reached a compared texel";
    EXPECT_GT(painted, 10000u) << "the color volume never reached a compared texel";
}

// Bakes every page of `baker`'s store at `file`: the coarse levels, then level 0 tile by tile.
std::string BakeWholeStore(TerrainSurfacePageBaker& baker, const TiledTerrainData& tiled, const std::filesystem::path& file)
{
    std::string failure = baker.CreateStore(file, 7u, 3u);
    for (uint32 tz = 0; tz < tiled.Config.TilesPerAxisZ && failure.empty(); ++tz)
        for (uint32 tx = 0; tx < tiled.Config.TilesPerAxisX && failure.empty(); ++tx)
            failure = baker.BakePages(file, TilePageBatch(tiled, tx, tz));
    return failure.empty() ? baker.Finish() : failure;
}

// The hash of every stored page of the store at `file`, level by level.
std::vector<uint64> StorePageHashes(const std::filesystem::path& file,
                                    std::span<const PageStreaming::PageStoreLevel> levels,
                                    PageStreaming::PageFieldKind plane = PageStreaming::PageFieldKind::Splat)
{
    PageStreaming::PageStoreReader store;
    EXPECT_EQ(store.Open(file, plane), "");
    std::vector<uint64> hashes;
    ByteBuffer bytes;
    for (uint32 level = 0; level < levels.size(); ++level)
        for (uint32 pz = 0; pz < levels[level].PagesZ; ++pz)
            for (uint32 px = 0; px < levels[level].PagesX; ++px)
            {
                const PageStreaming::PageAddress address{0, static_cast<uint8>(level), px, pz};
                const bool read = store.ReadPageBytes(address, bytes);
                hashes.push_back(read ? Hashing::Fnv1a64(bytes.Data(), bytes.Size()) : 0u);
            }
    return hashes;
}

// The level-0 pages whose bake by `baker` reads a sample of `changed`.
std::vector<PageStreaming::PageAddress> Level0PagesReading(const TerrainSurfacePageBaker& baker,
                                                           const PageStreaming::PageSampleRect& changed)
{
    const PageStreaming::PageSampleRect pages = baker.PagesReading(changed).front();
    std::vector<PageStreaming::PageAddress> addresses;
    for (uint32 z = pages.MinZ; z <= pages.MaxZ; ++z)
        for (uint32 x = pages.MinX; x <= pages.MaxX; ++x)
            addresses.push_back(PageStreaming::PageAddress{0, 0, x, z});
    return addresses;
}

// The pages of every level that `access` holds and whose bake by `baker` reads a sample of `changed`:
// the pages that an edit of `changed` bakes again.
std::vector<PageStreaming::PageAddress> PresentPagesReading(const TerrainSurfacePageBaker& baker,
                                                            const PageStreaming::PageStoreAccess& access,
                                                            const PageStreaming::PageSampleRect& changed)
{
    const std::vector<PageStreaming::PageSampleRect> reading = baker.PagesReading(changed);
    std::vector<PageStreaming::PageAddress> addresses;
    for (uint32 level = 0; level < reading.size(); ++level)
        for (uint32 z = reading[level].MinZ; z <= reading[level].MaxZ; ++z)
            for (uint32 x = reading[level].MinX; x <= reading[level].MaxX; ++x)
                if (const PageStreaming::PageAddress address{0, static_cast<uint8>(level), x, z};
                    !access.Fetch(address).Absent)
                    addresses.push_back(address);
    return addresses;
}

// A paint dab on layer 3 at radius 14 m one tile from the terrain's corner on both axes: where four
// tiles meet on a square terrain, and on the far edge at the tile seam on a terrain one tile deep.
ECS::EntityHandle AddCornerPaintDab(SplatStoreTerrain& terrain)
{
    const ECS::EntityHandle dab = terrain.World.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Circle;
    volume.Radius = 14.0f;
    volume.Falloff = 4.0f;
    terrain.World.AddComponentImmediate<Components::TerrainModifierVolume>(dab, volume);
    Components::TerrainPaintLayerEffect paint{};
    paint.LayerIndex = 3;
    paint.Strength = 0.8f;
    terrain.World.AddComponentImmediate<Components::TerrainPaintLayerEffect>(dab, paint);
    Components::WorldTransform at{};
    at.Position.X = terrain.Tiled->Corner().Float32X() + terrain.Tiled->Config.TileWorldSize;
    at.Position.Z = terrain.Tiled->Corner().Float32Z() + terrain.Tiled->Config.TileWorldSize;
    terrain.World.AddComponentImmediate<Components::WorldTransform>(dab, at);
    return dab;
}

// A brush dab on the corner of four tiles of a 2 by 2 tile terrain publishes its rect. The pages
// that read the rect bake again with their ancestors, and the store is then the full bake of the
// painted terrain. The undo returns every page to its hash before the dab.
TEST(TerrainRegionBake, AStrokeRebakesThePagesItsRectReachesAndItsUndoRestoresThem)
{
    SplatStoreTerrain terrain(2u, 2u);
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    JobSystem::WorkStealingThreadPool pool(4);
    TerrainSurfacePageBaker baker(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                           SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                           GeneratedHeightPages(provider, tiled), &pool);
    ScopedStoreFolder folder("stroke");
    const std::filesystem::path file = folder.Path() / "stroked.gepage";
    ASSERT_EQ(BakeWholeStore(baker, tiled, file), "");
    const std::vector<uint64> before = StorePageHashes(file, levels);

    const ECS::EntityHandle dab = AddCornerPaintDab(terrain);
    tiled.SurfaceChangedSince = tiled.SurfaceVersion; // the reader took the record
    const uint64 unpainted = tiled.SurfaceVersion;
    terrain.World.SwapLifecycleEvents();
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    ASSERT_GT(tiled.SurfaceVersion, unpainted) << "the dab published no surface rect";
    const uint32 corner = tiled.Config.TileConfig.HeightmapWidth - 1u;
    ASSERT_GT(TileSplatTexel(tiled, corner, corner)[3], 100u) << "the tile bake did not paint the dab";
    EXPECT_EQ(tiled.SurfaceChangedSince, unpainted);
    EXPECT_EQ(tiled.SurfaceChangedPlanes, kEverySurfacePlane);
    EXPECT_LT(tiled.SurfaceChanged.Width(), 64u);
    EXPECT_LT(tiled.SurfaceChanged.Height(), 64u);
    const std::vector<PageStreaming::PageAddress> pages = Level0PagesReading(baker, tiled.SurfaceChanged);
    ASSERT_FALSE(pages.empty());
    EXPECT_LE(pages.size(), 4u);
    baker.SetInputs(terrain.SurfaceSnapshot(), 7u, GeneratedHeightPages(provider, tiled));
    const uint64 writtenBefore = baker.PagesWritten();
    ASSERT_EQ(baker.BakePages(file, pages), "");
    ASSERT_EQ(baker.Finish(), "");
    // The dab's pages and at most one ancestor each per coarser level.
    EXPECT_GT(baker.PagesWritten(), writtenBefore);
    EXPECT_LE(baker.PagesWritten() - writtenBefore, pages.size() * levels.size());

    TerrainSurfacePageBaker fresh(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                           SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                           GeneratedHeightPages(provider, tiled), &pool);
    const std::filesystem::path full = folder.Path() / "full.gepage";
    ASSERT_EQ(BakeWholeStore(fresh, tiled, full), "");
    const std::vector<uint64> painted = StorePageHashes(file, levels);
    EXPECT_EQ(painted, StorePageHashes(full, levels));
    EXPECT_NE(painted, before);

    const uint64 paintedVersion = tiled.SurfaceVersion;
    terrain.World.DestroyEntityImmediate(dab);
    terrain.World.SwapLifecycleEvents();
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    ASSERT_GT(tiled.SurfaceVersion, paintedVersion) << "the undo published no surface rect";
    baker.SetInputs(terrain.SurfaceSnapshot(), 7u, GeneratedHeightPages(provider, tiled));
    ASSERT_EQ(baker.BakePages(file, Level0PagesReading(baker, tiled.SurfaceChanged)), "");
    ASSERT_EQ(baker.Finish(), "");
    EXPECT_EQ(StorePageHashes(file, levels), before);
}

// Makes the normal store of `terrain` at `file` with every coarse level baked from its own heights, then
// bakes each job of `jobs` in turn. Returns the pages the jobs wrote with new bytes.
uint64 BakeJobsOverCoarseLevels(SplatStoreTerrain& terrain, const PageStreaming::GeneratedHeightPageProvider& provider,
                                JobSystem::WorkStealingThreadPool& pool, const std::filesystem::path& file,
                                std::span<const std::vector<PageStreaming::PageAddress>> jobs)
{
    TerrainSurfacePageBaker baker(terrain.SurfaceSnapshot(),
                                  PageStreaming::PageFieldKind::Normal,
                                  SurfaceAccess(*terrain.Tiled, PageStreaming::PageFieldKind::Normal),
                                  GeneratedHeightPages(provider, *terrain.Tiled), &pool);
    EXPECT_EQ(baker.CreateStore(file, 7u, 1u), "");
    const uint64 coarsePages = baker.PagesWritten();
    for (const std::vector<PageStreaming::PageAddress>& job : jobs)
    {
        EXPECT_EQ(baker.BakePages(file, job), "");
        EXPECT_EQ(baker.Finish(), "");
    }
    return baker.PagesWritten() - coarsePages;
}

// One job of two pages far apart refilters the coarser pages that read them, each once, and no page
// between them: the store is the store of two jobs of one page each, made with fewer page writes.
TEST(TerrainRegionBake, AJobOfTwoDistantPagesRefiltersOnlyTheCoarserPagesThatReadThem)
{
    SplatStoreTerrain terrain(12u, 1u, StoreTiles::None);
    ASSERT_NE(terrain.Tiled, nullptr);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(*terrain.Tiled);
    ASSERT_GE(levels.size(), 5u);
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(*terrain.Tiled));
    JobSystem::WorkStealingThreadPool pool(4);
    const PageStreaming::PageAddress nearPage{0, 0, 2u, 0u};
    const PageStreaming::PageAddress farPage{0, 0, levels[0].PagesX - 3u, 0u};
    // The level-2 page beside an ancestor can read the same page through its apron, so the ancestors are four apart.
    ASSERT_GE(farPage.Parent().Parent().X, nearPage.Parent().Parent().X + 4u)
        << "every level-2 page between the two pages can read one of them";
    const std::vector<PageStreaming::PageAddress> oneJob[] = {{nearPage, farPage}};
    const std::vector<PageStreaming::PageAddress> twoJobs[] = {{nearPage}, {farPage}};
    ScopedStoreFolder folder("distant-pages");
    const std::filesystem::path together = folder.Path() / "together.gepage";
    const std::filesystem::path apart = folder.Path() / "apart.gepage";
    const uint64 writtenTogether = BakeJobsOverCoarseLevels(terrain, provider, pool, together, oneJob);
    const uint64 writtenApart = BakeJobsOverCoarseLevels(terrain, provider, pool, apart, twoJobs);
    RecordProperty("PagesWrittenByOneJob", std::to_string(writtenTogether));
    RecordProperty("PagesWrittenByTwoJobs", std::to_string(writtenApart));
    EXPECT_EQ(StorePageHashes(together, levels, PageStreaming::PageFieldKind::Normal),
              StorePageHashes(apart, levels, PageStreaming::PageFieldKind::Normal))
        << "the job rewrote coarser pages that read neither page";
    EXPECT_LT(writtenTogether, writtenApart) << "one job writes each shared ancestor once, two jobs write it twice";
}

// Gives the terrain of `terrain` scene `scene`, a scene tag and the cache folder `folder`, then
// runs one update: the driver opens the terrain's surface stores.
void GiveSurfaceStores(SplatStoreTerrain& terrain, const std::filesystem::path& folder, const GUID& scene)
{
    HeightPageStoreLocation cache;
    cache.CacheDirectory = folder;
    TerrainService::Get().SetHeightPageStoreLocation(cache);
    terrain.World.AddComponentImmediate(terrain.Entity, Components::MakeSceneEntityTag("terrain-near"));
    terrain.World.GetComponentForWrite<Components::Terrain>(terrain.Entity)->BakeOriginScene = scene;
    terrain.Tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
}

TiledTerrainHandle TiledHandleOf(const SplatStoreTerrain& terrain)
{
    const Components::Terrain& component = *terrain.World.GetComponent<Components::Terrain>(terrain.Entity);
    return TiledTerrainHandle{component.TiledTerrainHandle, component.TiledTerrainGeneration};
}

// Updates `terrain` past the settle of an edit made before the call, then until its driver has no
// page to bake for two frames, at most `frames` frames. False when pages stay. The pages of a request
// made after the stores open queue at the next frame.
bool SettleSurfacePages(SplatStoreTerrain& terrain, uint32 frames)
{
    uint32 quietFrames = 0;
    for (uint32 frame = 1; frame <= frames; ++frame)
    {
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        quietFrames = terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain)) == 0u ? quietFrames + 1u : 0u;
        if (frame > TerrainSurfacePageDriver::kSurfaceSettleFrames && quietFrames >= 2u)
            return true;
    }
    return false;
}

// The frames a terrain of `level0` takes to bake every page of the levels from level 0 up (one job of
// kPagesAJob pages a frame), with the settle, the frame of the open and the two frames with no page that
// SettleSurfacePages waits for. A view that wants every level-0 page can also want their coarser pages.
uint32 FramesToSettle(const PageStreaming::PageStoreLevel& level0)
{
    std::size_t pages = 0;
    for (uint32 x = level0.PagesX, z = level0.PagesZ;; x = (x + 1u) / 2u, z = (z + 1u) / 2u)
    {
        pages += static_cast<std::size_t>(x) * z;
        if (x == 1u && z == 1u)
            break;
    }
    return static_cast<uint32>((pages + TerrainSurfacePageDriver::kPagesAJob - 1u) /
                               TerrainSurfacePageDriver::kPagesAJob) +
           TerrainSurfacePageDriver::kSurfaceSettleFrames + 3u;
}

// The vertical field of view of the views that the tests request surface pages for.
constexpr float32 kSurfaceViewFov = 1.0f;
// A vertical field of view so wide that level 0 ends about 190 m from the eye, and each next level at twice the
// distance: the view wants pages of every level below the pinned ones of a 3 by 3 tile terrain, and few of each.
constexpr float32 kWideSurfaceViewFov = 2.8f;
// An eye that is high in the wide view, with the ground under it inside the reach of level 0.
constexpr float32 kHighWideViewEye = 72.0f;
// A vertical field of view so narrow that a camera at the terrain's middle wants every level-0 surface page.
constexpr float32 kEveryLevel0Fov = 1.0e-4f;

// The surface request of `tiled` on its level-0 lattice, at one texel a sample.
SurfacePagedRequest SurfaceRequestOf(const TiledTerrainData& tiled)
{
    const PageStreaming::PageStoreLevel level0 = TileLatticeLevels(tiled).front();
    SurfacePagedRequest request;
    request.Terrain = tiled.GlobalGpuHandleIndex;
    request.Source = &tiled.SurfacePages;
    request.Shape.LatticeSizeX = static_cast<float32>(level0.SamplesX - 1u);
    request.Shape.LatticeSizeZ = static_cast<float32>(level0.SamplesZ - 1u);
    request.Shape.SamplesX = level0.SamplesX;
    request.Shape.SamplesZ = level0.SamplesZ;
    request.Shape.MaxHeight = 1.0f;
    return request;
}

// A camera at `position` that looks every way, as the tests request surface pages for.
PageRequestCamera SurfaceCameraAt(const Mathematics::Vector3& position)
{
    return PageRequestCamera{Mathematics::WorldPosition::FromVector3(position), Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                             0.5f, false};
}

// An eye one sample over the middle of the lattice whose level 0 is `level0`.
Mathematics::Vector3 TerrainMiddleEye(const PageStreaming::PageStoreLevel& level0)
{
    return Mathematics::Vector3{static_cast<float32>(level0.SamplesX) * 0.5f, 1.0f,
                                static_cast<float32>(level0.SamplesZ) * 0.5f};
}

// Requests the surface stream of `terrain` for one camera at `position` that looks every way, with the
// vertical field of view `verticalFov`. The driver bakes the pages the request wants that a store lacks,
// at its next frames.
void RequestSurfacePages(SplatStoreTerrain& terrain, const Mathematics::Vector3& position, float32 verticalFov)
{
    TerrainPages& streams = TerrainService::Get().GetTerrainPages();
    streams.Update(0u, 1.0f / 60.0f, false, 2u); // configures the fields
    const PageRequestCamera camera = SurfaceCameraAt(position);
    streams.Surface().Request(SurfaceRequestOf(*terrain.Tiled), std::span(&camera, 1),
                              MakePageLevelView(kPageLevelReferenceRows, verticalFov, kSurfacePageTargetPixels));
}

// The wanted pages of the last surface request of `terrain` below `pinnedLevel`.
std::vector<PageStreaming::PageAddress> WantedBelow(const SplatStoreTerrain& terrain, uint32 pinnedLevel)
{
    std::vector<PageStreaming::PageAddress> wanted;
    for (const PageStreaming::PageWant& want :
         TerrainService::Get().GetTerrainPages().Surface().WantedPages(terrain.Tiled->GlobalGpuHandleIndex))
        if (want.Address.Level < pinnedLevel)
            wanted.push_back(want.Address);
    return wanted;
}

// Wants every level-0 page of `terrain`'s surface: a camera at the terrain's middle with a field of view
// so narrow that every page wants level 0. The bake that the driver then runs is the whole store.
void WantEveryLevel0SurfacePage(SplatStoreTerrain& terrain)
{
    const PageStreaming::PageStoreLevel level0 = TileLatticeLevels(*terrain.Tiled).front();
    RequestSurfacePages(terrain, TerrainMiddleEye(level0), kEveryLevel0Fov);
    std::size_t wanted = 0;
    for (const PageStreaming::PageAddress& page : WantedBelow(terrain, 1u))
        wanted += page.Level == 0u;
    ASSERT_EQ(wanted, static_cast<std::size_t>(level0.PagesX) * level0.PagesZ) << "a level-0 page is not wanted";
}

// The pages of `levels` below `pinnedLevel` that `access` holds.
std::vector<PageStreaming::PageAddress> PresentBelow(const PageStreaming::PageStoreAccess& access,
                                                     std::span<const PageStreaming::PageStoreLevel> levels,
                                                     uint32 pinnedLevel)
{
    std::vector<PageStreaming::PageAddress> present;
    for (uint32 level = 0; level < pinnedLevel && level < levels.size(); ++level)
        for (uint32 z = 0; z < levels[level].PagesZ; ++z)
            for (uint32 x = 0; x < levels[level].PagesX; ++x)
                if (access.Fetch(PageStreaming::PageAddress{0, static_cast<uint8>(level), x, z}).Bytes)
                    present.push_back(PageStreaming::PageAddress{0, static_cast<uint8>(level), x, z});
    return present;
}

// The pinned level of the surface stores of `terrain`: the finest level whose every page the open made.
uint32 OpenedPinnedLevel(const PageStreaming::PageStoreAccess& access, std::span<const PageStreaming::PageStoreLevel> levels)
{
    uint32 pinned = static_cast<uint32>(levels.size());
    for (uint32 level = pinned; level-- > 0u && pinned == level + 1u;)
    {
        bool whole = true;
        for (uint32 z = 0; z < levels[level].PagesZ && whole; ++z)
            for (uint32 x = 0; x < levels[level].PagesX && whole; ++x)
                whole = !access.Fetch(PageStreaming::PageAddress{0, static_cast<uint8>(level), x, z}).Absent;
        if (whole)
            pinned = level;
    }
    return pinned;
}

// The count of the wanted pages of the last surface request of `terrain` below the pinned level of its
// open splat store. A store just opened holds none of them, so the driver queues all of them.
std::size_t WantedBelowPinnedCount(SplatStoreTerrain& terrain)
{
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(TiledHandleOf(terrain), PageStreaming::PageFieldKind::Splat);
    if (!access)
        return 0u;
    return WantedBelow(terrain, OpenedPinnedLevel(*access, TileLatticeLevels(*terrain.Tiled))).size();
}

// The surface stream wants pages for a camera at eye height over a far corner: level-0 pages there and
// coarser pages farther out. The open queues no page; the driver bakes the wanted pages that a store lacks
// and their ancestors, and no other page, so most level-0 pages of the lattice are never baked.
TEST(TerrainRegionBake, TheDriverBakesOnlyThePagesTheSurfaceStreamWants)
{
    SplatStoreTerrain terrain(3u, 3u, StoreTiles::None);
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("wanted-only");
    GiveSurfaceStores(terrain, folder.Path(), GUID::Generate());
    const TiledTerrainHandle handle = TiledHandleOf(terrain);
    EXPECT_EQ(terrain.System.SurfacePages().PendingPages(handle), 0u) << "the open queues pages no view wants";
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(access, nullptr);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(*terrain.Tiled);
    const PageStreaming::PageStoreLevel& level0 = levels.front();
    const uint32 pinned = OpenedPinnedLevel(*access, levels);

    RequestSurfacePages(terrain,
                        Mathematics::Vector3{static_cast<float32>(level0.SamplesX) - 2.0f, 2.0f,
                                             static_cast<float32>(level0.SamplesZ) - 2.0f},
                        kWideSurfaceViewFov);
    std::vector<PageStreaming::PageAddress> wanted = WantedBelow(terrain, pinned);
    const std::size_t wantedLevel0 = std::ranges::count_if(wanted, [](const auto& page) { return page.Level == 0u; });
    ASSERT_GT(wantedLevel0, 0u) << "the test needs level-0 pages at the camera";
    const std::size_t level0Pages = static_cast<std::size_t>(level0.PagesX) * level0.PagesZ;
    ASSERT_LT(wantedLevel0, level0Pages) << "the test needs level-0 pages that the camera does not want";

    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(level0)));
    std::vector<PageStreaming::PageAddress> present = PresentBelow(*access, levels, pinned);
    // BakePages bakes the absent ancestors of a page with it.
    for (std::size_t index = 0, count = wanted.size(); index < count; ++index)
        for (PageStreaming::PageAddress page = wanted[index].Parent(); page.Level < pinned; page = page.Parent())
            wanted.push_back(page);
    std::ranges::sort(wanted);
    wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
    std::ranges::sort(present);
    EXPECT_EQ(present, wanted) << "the bake holds a page the stream does not want, or lacks a wanted page";
}

// From high above the middle, the stream wants pages of several levels below the pinned ones. No job bakes
// a wanted page of a level coarser than a wanted page that an earlier job baked: the coarsest level first.
TEST(TerrainRegionBake, AViewFromHighAboveBakesTheCoarsestWantedLevelFirst)
{
    SplatStoreTerrain terrain(3u, 3u, StoreTiles::None);
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("coarsest-first");
    GiveSurfaceStores(terrain, folder.Path(), GUID::Generate());
    const TiledTerrainHandle handle = TiledHandleOf(terrain);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(access, nullptr);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(*terrain.Tiled);
    const PageStreaming::PageStoreLevel& level0 = levels.front();
    const uint32 pinned = OpenedPinnedLevel(*access, levels);
    ASSERT_GE(pinned, 2u) << "the test needs two levels below the pinned ones";

    RequestSurfacePages(terrain,
                        Mathematics::Vector3{static_cast<float32>(level0.SamplesX) * 0.5f, kHighWideViewEye,
                                             static_cast<float32>(level0.SamplesZ) * 0.5f},
                        kWideSurfaceViewFov);
    const std::vector<PageStreaming::PageAddress> wanted = WantedBelow(terrain, pinned);
    ASSERT_GT(wanted.size(), TerrainSurfacePageDriver::kPagesAJob) << "the order needs more than one job";
    ASSERT_TRUE(std::ranges::any_of(wanted, [](const auto& page) { return page.Level == 0u; }))
        << "the test needs a wanted level-0 page";
    ASSERT_TRUE(std::ranges::any_of(wanted, [](const auto& page) { return page.Level > 0u; }))
        << "the test needs a wanted page of a level between level 0 and the pinned levels";

    // The wanted pages not yet baked. An ancestor that BakePages bakes with its page is not counted.
    std::vector<PageStreaming::PageAddress> waiting = wanted;
    uint32 coarsest = pinned;
    // The driver queues the wanted pages at its first frame; a job bakes at least one wanted page.
    const std::size_t frames = wanted.size() + TerrainSurfacePageDriver::kSurfaceSettleFrames + 1u;
    for (std::size_t job = 0;
         job < frames && (job == 0u || terrain.System.SurfacePages().PendingPages(handle) > 0u); ++job)
    {
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        // A job can end one level and start the next finer one.
        uint32 finest = pinned;
        uint32 coarsestOfJob = 0;
        std::erase_if(waiting, [&](const PageStreaming::PageAddress& page) {
            if (!access->Fetch(page).Bytes)
                return false;
            finest = std::min<uint32>(finest, page.Level);
            coarsestOfJob = std::max<uint32>(coarsestOfJob, page.Level);
            return true;
        });
        if (finest == pinned)
            continue;
        EXPECT_LE(coarsestOfJob, coarsest) << "job " << job << " baked level " << coarsestOfJob << " after level "
                                           << coarsest;
        coarsest = finest;
    }
    EXPECT_EQ(terrain.System.SurfacePages().PendingPages(handle), 0u);
    EXPECT_TRUE(waiting.empty()) << waiting.size() << " wanted pages did not bake";
    EXPECT_EQ(coarsest, 0u) << "the wanted level-0 pages did not bake";
}

// The open makes the pinned levels; a view from high above bakes a wanted coarse page direct, with no
// level-0 page under it. A paint dab under that page bakes it again: the far field sees the edit.
TEST(TerrainRegionBake, APaintDabUnderAPresentDirectCoarsePageChangesThatPage)
{
    SplatStoreTerrain terrain(3u, 3u, StoreTiles::None);
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    ScopedStoreFolder folder("direct-edit");
    GiveSurfaceStores(terrain, folder.Path(), GUID::Generate());
    const TiledTerrainHandle handle = TiledHandleOf(terrain);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(access, nullptr);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    const PageStreaming::PageStoreLevel& level0 = levels.front();
    const uint32 pinned = OpenedPinnedLevel(*access, levels);
    // The dab's corner is about 740 m from the eye: past the reach of level 0 and nearer than the pinned levels.
    RequestSurfacePages(terrain, Mathematics::Vector3{500.0f, kHighWideViewEye, 500.0f}, kWideSurfaceViewFov);
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(level0)));

    // The finest present page over the dab's corner sample, and no level-0 page there.
    const uint32 corner = tiled.Config.TileConfig.HeightmapWidth - 1u;
    std::optional<PageStreaming::PageAddress> direct;
    for (uint32 level = 1; level < levels.size() && !direct; ++level)
    {
        const uint32 side = PageStreaming::kPageOwnedSamples << level;
        const PageStreaming::PageAddress page{0, static_cast<uint8>(level), corner / side, corner / side};
        if (access->Fetch(page).Bytes)
            direct = page;
    }
    ASSERT_TRUE(direct.has_value());
    ASSERT_LT(direct->Level, pinned) << "the test needs a wanted page over the dab, not a page that the open made";
    const PageStreaming::PageAddress cornerLevel0{0, 0, corner / PageStreaming::kPageOwnedSamples,
                                                  corner / PageStreaming::kPageOwnedSamples};
    ASSERT_EQ(access->Fetch(cornerLevel0).Bytes, nullptr) << "the test needs no level-0 page under the dab";
    const std::vector<uint8> unpainted = *access->Fetch(*direct).Bytes;

    AddCornerPaintDab(terrain);
    terrain.World.SwapLifecycleEvents();
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(level0)));
    const std::shared_ptr<const std::vector<uint8>> painted = access->Fetch(*direct).Bytes;
    ASSERT_NE(painted, nullptr);
    EXPECT_NE(*painted, unpainted) << "level " << static_cast<int>(direct->Level)
                                   << " page under the dab keeps its bytes from before the dab";
    EXPECT_EQ(access->Fetch(cornerLevel0).Bytes, nullptr) << "the edit baked a level-0 page that no view wants";
}

// The queue gives the edit pages first, then the wanted pages that a plane lacks: the coarsest level first,
// the nearest page first in a level. A page that a job baked, and its ancestors, are not queued again.
TEST(TerrainRegionBake, TheBakeQueueGivesTheCoarsestWantedLevelFirstAndTheNearestPageFirstInALevel)
{
    constexpr std::size_t kBlockPages = 16u;
    constexpr uint8 kPlane = 1u;
    const std::vector<PageStreaming::PageStoreLevel> levels{
        PageStreaming::PageStoreLevel{0, 0, 16, 16, 0}, PageStreaming::PageStoreLevel{0, 0, 8, 8, 0},
        PageStreaming::PageStoreLevel{0, 0, 4, 4, 0}, PageStreaming::PageStoreLevel{0, 0, 2, 2, 0}};
    TerrainSurfaceBakeQueue queue;
    queue.Reset(levels, 3u);
    queue.SetPresent(SurfacePlaneLayout{kPlane, {}});
    const auto want = [](uint8 level, uint32 x, uint32 z, float32 distance) {
        PageStreaming::PageWant entry;
        entry.Address = PageStreaming::PageAddress{0, level, x, z};
        entry.Distance = distance;
        return entry;
    };
    // The pinned level 3 is never queued.
    const std::vector<PageStreaming::PageWant> wanted{want(0, 13, 14, 1.0f), want(1, 0, 0, 50.0f), want(3, 1, 1, 0.0f),
                                                      want(1, 5, 5, 10.0f),  want(2, 1, 1, 100.0f), want(0, 0, 0, 0.5f)};
    queue.Want(wanted);
    EXPECT_EQ(queue.Size(), 5u);
    std::vector<SurfaceBakePage> out;
    queue.QueueNext(std::vector<SurfaceBakePage>{SurfaceBakePage{PageStreaming::PageAddress{0, 2, 3, 3}, kPlane}});
    queue.Take(kBlockPages, out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out.front().Address, (PageStreaming::PageAddress{0, 2, 3, 3})) << "the edit page is not first";

    queue.Take(kBlockPages, out);
    std::vector<PageStreaming::PageAddress> order;
    for (const SurfaceBakePage& page : out)
        order.push_back(page.Address);
    const std::vector<PageStreaming::PageAddress> expected{
        PageStreaming::PageAddress{0, 2, 1, 1}, PageStreaming::PageAddress{0, 1, 5, 5}, PageStreaming::PageAddress{0, 1, 0, 0},
        PageStreaming::PageAddress{0, 0, 0, 0}, PageStreaming::PageAddress{0, 0, 13, 14}};
    EXPECT_EQ(order, expected);

    // A job baked level-0 page (13, 14): it and its ancestors (6, 7) and (3, 3) are present.
    queue.MarkBaked(std::vector<SurfaceBakePage>{SurfaceBakePage{PageStreaming::PageAddress{0, 0, 13, 14}, kPlane}});
    queue.Want(std::vector<PageStreaming::PageWant>{want(0, 13, 14, 1.0f), want(1, 6, 7, 2.0f), want(2, 3, 3, 3.0f),
                                                    want(0, 12, 14, 1.0f)});
    queue.Take(kBlockPages, out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out.front().Address, (PageStreaming::PageAddress{0, 0, 12, 14}));
    EXPECT_TRUE(queue.Empty());
}

// The open bakes the pinned levels whole, and the stream wants them as its pinned set: on a lattice
// where the surface and height profiles give different floors, both pin the surface profile's level.
TEST(TerrainRegionBake, TheSurfaceStoreOpenPinsTheLevelTheSurfaceStreamPins)
{
    constexpr uint32 kTilesPerAxis = 32u;
    ScopedTerrainService scoped;
    TerrainService& service = TerrainService::Get();
    TiledTerrainConfig config{};
    config.WorldSizeX = static_cast<float32>(kTilesPerAxis) * kTiledTileWorld;
    config.WorldSizeZ = config.WorldSizeX;
    config.HeightScale = kTiledHeightScale;
    config.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = service.CreateTiledTerrain(config);
    TiledTerrainData& tiled = *service.GetTiledTerrainData(handle);
    ASSERT_EQ(tiled.Config.TilesPerAxisX, kTilesPerAxis);

    // The stream's pinned level: its requester on the surface lattice and the surface profile's slots.
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    PageRequestTerrain shape;
    shape.SamplesX = levels.front().SamplesX;
    shape.SamplesZ = levels.front().SamplesZ;
    shape.LatticeSizeX = tiled.Config.WorldSizeX;
    shape.LatticeSizeZ = tiled.Config.WorldSizeZ;
    shape.CacheSlots = PlatformSurfacePageProfile().Slots;
    PageRequester stream;
    stream.Configure(shape, PageRequestArea::Wedge);
    const uint32 pinned = stream.FirstPinnedLevel();
    ASSERT_GT(pinned, 0u) << "the test needs a lattice the surface stream does not pin whole";
    ASSERT_NE(pinned, FirstPinnedPageLevel(levels, 1u, shape.Level0TexelX(), PlatformHeightPageProfile().Slots))
        << "the test needs a lattice where the surface and height profiles give different floors";

    ECS::World world;
    TerrainModifierSystem system;
    RegisterModifierLifecycleEvents(world);
    const ECS::EntityHandle entity = CreateSquareTiledTerrainEntity(world, handle, kTilesPerAxis);
    Components::WorldTransform* transform = world.GetComponentForWrite<Components::WorldTransform>(entity);
    transform->Position.X = tiled.Corner().Float32X() + tiled.Config.WorldSizeX * 0.5f;
    transform->Position.Z = tiled.Corner().Float32Z() + tiled.Config.WorldSizeZ * 0.5f;
    CreateGlobalRulesModifier(world);
    system.Update(world, 1.0f / 60.0f);
    ScopedStoreFolder folder("pinned-floor");
    HeightPageStoreLocation cache;
    cache.CacheDirectory = folder.Path();
    service.SetHeightPageStoreLocation(cache);
    world.AddComponentImmediate<Components::SceneEntityTag>(entity, Components::MakeSceneEntityTag("terrain-pinned"));
    world.GetComponentForWrite<Components::Terrain>(entity)->BakeOriginScene = GUID::Generate();
    tiled.PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    system.Update(world, 1.0f / 60.0f);

    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        system.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(access, nullptr);
    // The open's pinned level: the finest level whose every page is present.
    uint32 opened = static_cast<uint32>(levels.size());
    for (uint32 level = static_cast<uint32>(levels.size()); level-- > 0u && opened == level + 1u;)
    {
        bool whole = true;
        for (uint32 z = 0; z < levels[level].PagesZ && whole; ++z)
            for (uint32 x = 0; x < levels[level].PagesX && whole; ++x)
                whole = !access->Fetch(PageStreaming::PageAddress{0, static_cast<uint8>(level), x, z}).Absent;
        if (whole)
            opened = level;
    }
    EXPECT_EQ(opened, pinned) << "the open pins a level the surface stream does not pin";
}

// A scene load makes the stores with the pinned levels whole and no level-0 page; a view that wants
// every level-0 page bakes them, one job of kPagesAJob pages a frame. A stroke bakes again, at its settle, only
// the pages that read its rect and their ancestors. Each settled store is the full bake of the terrain.
TEST(TerrainRegionBake, ASceneLoadMakesTheSurfaceStoresAndAStrokeRebakesOnlyItsPages)
{
    SplatStoreTerrain terrain(kTwoJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    ScopedStoreFolder folder("driver");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);

    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 2u) << "a terrain with no grass region and no color writer has Splat and Normal";
    EXPECT_EQ(stores[0].Plane, PageStreaming::PageFieldKind::Splat);
    EXPECT_EQ(stores[1].Plane, PageStreaming::PageFieldKind::Normal);
    const std::filesystem::path* splatFile = &stores[0].File;
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    {
        // The pinned levels are whole, from the top down; the levels below them hold no page yet.
        PageStreaming::PageStoreReader store;
        ASSERT_EQ(store.Open(*splatFile, PageStreaming::PageFieldKind::Splat), "");
        uint32 firstWhole = static_cast<uint32>(levels.size());
        for (uint32 level = static_cast<uint32>(levels.size()); level-- > 0u;)
        {
            std::size_t present = 0;
            for (uint32 pz = 0; pz < levels[level].PagesZ; ++pz)
                for (uint32 px = 0; px < levels[level].PagesX; ++px)
                    present += store.Layout().FindPresent(PageStreaming::PageAddress{0, static_cast<uint8>(level), px,
                                                                                     pz}) != nullptr;
            const std::size_t pages = static_cast<std::size_t>(levels[level].PagesX) * levels[level].PagesZ;
            if (present == pages && firstWhole == level + 1u)
                firstWhole = level;
            else
                EXPECT_EQ(present, 0u) << "level " << level << " is neither pinned nor empty";
        }
        EXPECT_LT(firstWhole, levels.size()) << "the top level is pinned";
        EXPECT_GT(firstWhole, 0u) << "the cold open bakes no level-0 page at once";
    }
    const Components::Terrain& component = *terrain.World.GetComponent<Components::Terrain>(terrain.Entity);
    const TiledTerrainHandle handle{component.TiledTerrainHandle, component.TiledTerrainGeneration};
    EXPECT_EQ(terrain.System.SurfacePages().PendingPages(handle), 0u) << "the open queues pages no view wants";
    WantEveryLevel0SurfacePage(terrain);
    const std::size_t wanted = WantedBelowPinnedCount(terrain);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    EXPECT_EQ(terrain.System.SurfacePages().PendingPages(handle), wanted - TerrainSurfacePageDriver::kPagesAJob)
        << "the driver bakes one job of kPagesAJob wanted pages a frame";
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));

    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    JobSystem::WorkStealingThreadPool pool(4);
    const ScopedStoreFolder reference("driver-full");
    const std::filesystem::path full = reference.Path() / "full.gepage";
    const auto expectFullBake = [&](const char* state) {
        TerrainSurfacePageBaker baker(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                               SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                               GeneratedHeightPages(provider, tiled), &pool);
        ASSERT_EQ(BakeWholeStore(baker, tiled, full), "");
        EXPECT_EQ(StorePageHashes(*splatFile, levels), StorePageHashes(full, levels)) << state;
        RemoveSurfaceStore(full);
    };
    expectFullBake("opened");
    const std::vector<uint64> before = StorePageHashes(*splatFile, levels);

    AddCornerPaintDab(terrain);
    terrain.World.SwapLifecycleEvents();
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    EXPECT_EQ(SceneSurfaceStores(folder.Path(), scene), stores) << "a stroke patches the stores in place";
    const std::vector<uint64> painted = StorePageHashes(*splatFile, levels);
    const TerrainSurfacePageBaker reader(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                  SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                  GeneratedHeightPages(provider, tiled), nullptr);
    const std::vector<PageStreaming::PageAddress> reading = Level0PagesReading(reader, tiled.SurfaceChanged);
    std::size_t changed = 0;
    std::size_t at = 0;
    for (uint32 level = 0; level < levels.size(); ++level)
        for (uint32 pz = 0; pz < levels[level].PagesZ; ++pz)
            for (uint32 px = 0; px < levels[level].PagesX; ++px, ++at)
            {
                if (painted[at] == before[at])
                    continue;
                ++changed;
                const bool readsRect = std::any_of(reading.begin(), reading.end(), [&](const auto& page) {
                    return page.X >> level == px && page.Z >> level == pz;
                });
                EXPECT_TRUE(readsRect) << "level " << level << " page (" << px << ", " << pz << ") changed";
            }
    EXPECT_GT(changed, 0u) << "the stroke changed no page";
    expectFullBake("painted");
}

// Sets the cache folder `folder` for the surface stores of `terrain`, with no scene and no scene tag.
void UseStoreCache(SplatStoreTerrain& terrain, const std::filesystem::path& folder)
{
    HeightPageStoreLocation cache;
    cache.CacheDirectory = folder;
    TerrainService::Get().SetHeightPageStoreLocation(cache);
    terrain.Tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
}

// The session folders in the cache `folder`.
std::vector<std::filesystem::path> SessionFolders(const std::filesystem::path& folder)
{
    std::vector<std::filesystem::path> sessions;
    std::error_code error;
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(FileSystem::ExtendedLengthPath(SessionStoreRoot(folder)), error))
        if (entry.is_directory(error))
            sessions.push_back(entry.path());
    return sessions;
}

// The session lock files in the cache `folder`.
std::vector<std::filesystem::path> SessionLockFiles(const std::filesystem::path& folder)
{
    std::vector<std::filesystem::path> locks;
    std::error_code error;
    for (const std::filesystem::directory_entry& entry :
         std::filesystem::directory_iterator(FileSystem::ExtendedLengthPath(SessionStoreRoot(folder)), error))
    {
        if (entry.is_regular_file(error) && PathToUtf8(entry.path().filename()).ends_with(".lock"))
            locks.push_back(entry.path());
    }
    return locks;
}

// The terrain part of the name of each surface store in the session folders of `folder` (the session
// GUID and the terrain's 16 hex digits), one entry a store, the samples caches not included.
std::vector<std::string> SessionStoreTerrains(const std::filesystem::path& folder)
{
    constexpr std::size_t kTerrainName = 36u + 1u + 16u;
    std::vector<std::string> terrains;
    std::error_code error;
    for (const std::filesystem::path& session : SessionFolders(folder))
        for (const std::filesystem::directory_entry& entry :
             std::filesystem::directory_iterator(FileSystem::ExtendedLengthPath(session), error))
        {
            const std::string name = PathToUtf8(entry.path().filename());
            if (name.ends_with(".gepage") && !name.ends_with(".samples.gepage"))
                terrains.push_back(name.substr(0, kTerrainName));
        }
    std::sort(terrains.begin(), terrains.end());
    return terrains;
}

// Formats the cache folder path and captured log lines for an assertion failure message.
std::string StoreFailureDetails(const std::filesystem::path& cache, std::span<const std::string> lines)
{
    std::string details = " (cache: " + PathToUtf8(cache);
    if (!lines.empty())
        details += "; log: " + Join(lines, " | ");
    details += ")";
    return details;
}

// A terrain whose scene is not saved bakes its surface stores into the session of the driver, apart
// from every other terrain. A save moves the terrain to its scene's stores and deletes its session
// stores; a deleted terrain deletes its session stores.
TEST(TerrainRegionBake, AnUnsavedTerrainBakesIntoTheSessionStoresUntilItsSceneIsSaved)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("session");
    UseStoreCache(terrain, folder.Path());
    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    Logger::Log::Flush();

    std::vector<std::string> stores = SessionStoreTerrains(folder.Path());
    ASSERT_EQ(stores.size(), 2u) << "an unsaved terrain has its Splat and Normal stores in the session"
                                 << StoreFailureDetails(folder.Path(), warnings);
    EXPECT_EQ(stores[0], stores[1]);
    EXPECT_TRUE(terrain.Tiled->SurfacePages.PinnedLevelsBaked)
        << "the streams read the session stores" << StoreFailureDetails(folder.Path(), warnings);
    EXPECT_EQ(terrain.Tiled->SurfacePages.Planes.size(), 2u) << StoreFailureDetails(folder.Path(), warnings);

    auto& service = TerrainService::Get();
    const TiledTerrainHandle otherHandle = service.CreateTiledTerrain(terrain.Tiled->Config);
    service.GetTiledTerrainData(otherHandle)->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    Components::Terrain otherTerrain = *terrain.World.GetComponent<Components::Terrain>(terrain.Entity);
    otherTerrain.TiledTerrainHandle = otherHandle.Index;
    otherTerrain.TiledTerrainGeneration = otherHandle.Generation;
    const ECS::EntityHandle otherEntity = terrain.World.CreateEntity();
    terrain.World.AddComponentImmediate<Components::Terrain>(otherEntity, otherTerrain);
    terrain.World.AddComponentImmediate<Components::WorldTransform>(
        otherEntity, TerrainTests::TransformOfATerrainWithItsCornerAt(otherHandle, otherTerrain));
    for (uint32 frame = 0; frame < 4u && SessionStoreTerrains(folder.Path()).size() < 4u; ++frame)
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
    Logger::Log::Flush();
    stores = SessionStoreTerrains(folder.Path());
    ASSERT_EQ(stores.size(), 4u) << "a second unsaved terrain has stores of its own"
                                 << StoreFailureDetails(folder.Path(), warnings);
    EXPECT_NE(stores[0], stores[2]) << "two unsaved terrains share no store";
    EXPECT_EQ(SessionFolders(folder.Path()).size(), 1u)
        << "one session a driver" << StoreFailureDetails(folder.Path(), warnings);

    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    Logger::Log::Flush();
    EXPECT_EQ(SceneSurfaceStores(folder.Path(), scene).size(), 2u)
        << "the save opens the scene's stores" << StoreFailureDetails(folder.Path(), warnings);
    EXPECT_EQ(SessionStoreTerrains(folder.Path()).size(), 2u)
        << "the save deletes the terrain's session stores" << StoreFailureDetails(folder.Path(), warnings);

    terrain.World.DestroyEntityImmediate(otherEntity);
    terrain.World.SwapLifecycleEvents();
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    Logger::Log::Flush();
    EXPECT_TRUE(SessionStoreTerrains(folder.Path()).empty())
        << "a deleted terrain deletes its session stores" << StoreFailureDetails(folder.Path(), warnings);
    EXPECT_EQ(SceneSurfaceStores(folder.Path(), scene).size(), 2u) << StoreFailureDetails(folder.Path(), warnings);
}

// A driver deletes its session with it. The first frame of a cache deletes a session that no process
// holds (an editor that stopped), and keeps the session of a live driver.
TEST(TerrainRegionBake, ADriverDeletesItsSessionAndTheSessionsOfStoppedEditors)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("session-sweep");
    UseStoreCache(terrain, folder.Path());
    const std::filesystem::path orphan = SessionStoreRoot(folder.Path()) / GUID::Generate().ToString();
    std::filesystem::create_directories(orphan);
    std::ofstream(orphan / "stopped.gepage") << "a store of a stopped editor";

    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    Logger::Log::Flush();
    EXPECT_FALSE(std::filesystem::exists(orphan)) << "the session of a stopped editor stays";
    ASSERT_EQ(SessionFolders(folder.Path()).size(), 1u) << StoreFailureDetails(folder.Path(), warnings);
    {
        TerrainSurfacePageDriver second;
        second.Update(terrain.World, TerrainService::Get(), terrain.System, nullptr);
        Logger::Log::Flush();
        EXPECT_EQ(SessionFolders(folder.Path()).size(), 2u)
            << "the sweep of a second driver deleted a live session" << StoreFailureDetails(folder.Path(), warnings);
        EXPECT_EQ(SessionStoreTerrains(folder.Path()).size(), 4u) << StoreFailureDetails(folder.Path(), warnings);
    }
    EXPECT_EQ(SessionFolders(folder.Path()).size(), 1u)
        << "a destroyed driver leaves its session" << StoreFailureDetails(folder.Path(), warnings);
    EXPECT_EQ(SessionStoreTerrains(folder.Path()).size(), 2u) << StoreFailureDetails(folder.Path(), warnings);
}

TEST(TerrainRegionBake, AStoreAndItsSamplesCacheWhosePathsAreLongerThan260CharactersAreRemoved)
{
    ScopedStoreFolder folder("long-removal");
    const std::filesystem::path file = TestUtils::FolderOfLength(folder.Path(), 300) / "normal.gepage";
    const std::filesystem::path samples = SurfaceSamplesCachePath(file);
    ASSERT_TRUE(std::filesystem::create_directories(FileSystem::ExtendedLengthPath(file.parent_path())));
    std::ofstream(FileSystem::ExtendedLengthPath(file)) << "a store";
    std::ofstream(FileSystem::ExtendedLengthPath(samples)) << "its samples cache";

    EXPECT_TRUE(RemoveSurfaceStore(file));
    EXPECT_FALSE(std::filesystem::exists(FileSystem::ExtendedLengthPath(file)));
    EXPECT_FALSE(std::filesystem::exists(FileSystem::ExtendedLengthPath(samples)));
}

TEST(TerrainRegionBake, TheSessionOfAStoppedEditorIsDeletedWhenItsPathsAreLongerThan260Characters)
{
    ScopedStoreFolder folder("long-session-sweep");
    const std::filesystem::path orphan = SessionStoreRoot(folder.Path()) / GUID::Generate().ToString();
    const std::filesystem::path deep = TestUtils::FolderOfLength(orphan, 300);
    ASSERT_TRUE(std::filesystem::create_directories(FileSystem::ExtendedLengthPath(deep)));
    std::ofstream(FileSystem::ExtendedLengthPath(deep / "stopped.gepage")) << "a store of a stopped editor";

    RemoveOrphanSessionStores(folder.Path());

    EXPECT_FALSE(std::filesystem::exists(orphan)) << "the session of a stopped editor stays";
}

// A driver that opens current stores again keeps them; a Normal store keeps its samples cache too.
TEST(TerrainRegionBake, ADriverKeepsTheCurrentStoresOfACacheWhosePathsAreLongerThan260Characters)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("kept-long");
    const std::filesystem::path cache = TestUtils::FolderOfLength(folder.Path(), 240);
    ASSERT_TRUE(std::filesystem::create_directories(cache));
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, cache, scene);
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(cache, scene);
    ASSERT_EQ(stores.size(), 2u);
    ASSERT_EQ(stores[1].Plane, PageStreaming::PageFieldKind::Normal);
    const FileIdentity normalBefore = ReadFileIdentity(stores[1].File);
    ASSERT_TRUE(normalBefore.Valid);

    TerrainService::Get().SetHeightPageStoreLocation(HeightPageStoreLocation{});
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    HeightPageStoreLocation location;
    location.CacheDirectory = cache;
    TerrainService::Get().SetHeightPageStoreLocation(location);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);

    EXPECT_EQ(ReadFileIdentity(stores[1].File), normalBefore) << "the Normal store was made again";
}

// A driver that cannot take its session lock opens no session: its unsaved terrain draws without
// surface pages, and it logs one warning with the reason.
TEST(TerrainRegionBake, ADriverWithoutItsSessionLockBakesNoSessionStores)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("no-lock");
    UseStoreCache(terrain, folder.Path());
    // A file in the place of the session root: the driver can make neither the root nor the lock in it.
    std::filesystem::create_directories(folder.Path());
    std::ofstream(SessionStoreRoot(folder.Path())) << "not a folder";
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        for (uint32 frame = 0; frame < 3u; ++frame)
            terrain.System.Update(terrain.World, 1.0f / 60.0f);
        Logger::Log::Flush();
    }
    EXPECT_TRUE(std::filesystem::is_regular_file(SessionStoreRoot(folder.Path())));
    EXPECT_TRUE(terrain.Tiled->SurfacePages.Planes.empty()) << "the terrain draws from session stores";
    const auto sessionWarning = [](const std::string& line) { return line.find("session") != std::string::npos; };
    EXPECT_EQ(std::count_if(warnings.begin(), warnings.end(), sessionWarning), 1);
    ASSERT_EQ(warnings.size(), 1u) << (warnings.empty() ? std::string{} : warnings.back());
    EXPECT_NE(warnings[0].find(PathToUtf8(SessionStoreRoot(folder.Path()))), std::string::npos) << warnings[0];
}

// The log line of an open names the stores it opened as a sentence lists them.
TEST(TerrainRegionBake, TheOpenLogLineNamesTheStoresItOpened)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("open-log");
    UseStoreCache(terrain, folder.Path());
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        Logger::Log::Info("TerrainRegionBakeTests sink is live");
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    const std::string opened = TestLog::FirstLineContaining(lines, "' opened ");
    EXPECT_NE(opened.find("' opened the splat and normal stores in "), std::string::npos)
        << StoreFailureDetails(folder.Path(), lines);
}

// A session cache whose own path is longer than 260 characters opens, sweeps orphan sessions and
// their lock files, writes stores, deletes its lock file on shutdown, lists scene stores and removes them.
TEST(TerrainRegionBake, AnUnsavedTerrainBakesAndCleansUpItsSessionStoresInACacheWhosePathIsLongerThan260Characters)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("long-session");
    const std::filesystem::path cache = TestUtils::FolderOfLength(folder.Path(), 300);
    const GUID orphanId = GUID::Generate();
    const std::filesystem::path orphan = SessionStoreDirectory(cache, orphanId);
    const std::filesystem::path orphanLock = SessionStoreLock(cache, orphanId);
    ASSERT_TRUE(std::filesystem::create_directories(FileSystem::ExtendedLengthPath(orphan)));
    std::ofstream(FileSystem::ExtendedLengthPath(orphan / "stopped.gepage")) << "a store of a stopped editor";
    std::ofstream(FileSystem::ExtendedLengthPath(orphanLock)) << "a lock of a stopped editor";

    UseStoreCache(terrain, cache);
    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    Logger::Log::Flush();

    EXPECT_FALSE(std::filesystem::exists(FileSystem::ExtendedLengthPath(orphan)))
        << "the orphan session stays" << StoreFailureDetails(cache, warnings);
    EXPECT_FALSE(std::filesystem::exists(FileSystem::ExtendedLengthPath(orphanLock)))
        << "the orphan session lock stays" << StoreFailureDetails(cache, warnings);
    ASSERT_EQ(SessionFolders(cache).size(), 1u) << StoreFailureDetails(cache, warnings);
    ASSERT_EQ(SessionLockFiles(cache).size(), 1u) << StoreFailureDetails(cache, warnings);
    ASSERT_EQ(SessionStoreTerrains(cache).size(), 2u) << StoreFailureDetails(cache, warnings);
    EXPECT_TRUE(terrain.Tiled->SurfacePages.PinnedLevelsBaked) << StoreFailureDetails(cache, warnings);
    EXPECT_EQ(terrain.Tiled->SurfacePages.Planes.size(), 2u) << StoreFailureDetails(cache, warnings);
    EXPECT_TRUE(warnings.empty()) << StoreFailureDetails(cache, warnings);

    {
        TerrainSurfacePageDriver second;
        second.Update(terrain.World, TerrainService::Get(), terrain.System, nullptr);
        Logger::Log::Flush();
        EXPECT_EQ(SessionFolders(cache).size(), 2u) << StoreFailureDetails(cache, warnings);
        EXPECT_EQ(SessionLockFiles(cache).size(), 2u) << StoreFailureDetails(cache, warnings);
        EXPECT_EQ(SessionStoreTerrains(cache).size(), 4u) << StoreFailureDetails(cache, warnings);
    }
    EXPECT_EQ(SessionFolders(cache).size(), 1u) << "a destroyed driver leaves its session";
    EXPECT_EQ(SessionLockFiles(cache).size(), 1u) << "a destroyed driver leaves its session lock file";
    EXPECT_EQ(SessionStoreTerrains(cache).size(), 2u) << StoreFailureDetails(cache, warnings);

    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, cache, scene);
    Logger::Log::Flush();
    const std::vector<SceneSurfaceStore> sceneStores = SceneSurfaceStores(cache, scene);
    ASSERT_EQ(sceneStores.size(), 2u) << "the save opens the scene's stores" << StoreFailureDetails(cache, warnings);
    EXPECT_TRUE(SessionStoreTerrains(cache).empty())
        << "the save deletes the terrain's session stores" << StoreFailureDetails(cache, warnings);

    TerrainService::Get().SetHeightPageStoreLocation(HeightPageStoreLocation{});
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    RemoveSurfaceStores(cache, scene, "terrain-near", PageStreaming::PageFieldKind::Splat);
    const std::vector<SceneSurfaceStore> remaining = SceneSurfaceStores(cache, scene);
    ASSERT_EQ(remaining.size(), 1u) << StoreFailureDetails(cache, warnings);
    EXPECT_EQ(remaining[0].Plane, PageStreaming::PageFieldKind::Normal);
}

// When no surface store can be created, each failure warning names the path and the system's reason,
// and the driver does not log an empty "' opened " line.
TEST(TerrainRegionBake, AFailedStoreOpenWarnsWithThePathAndReasonAndLogsNoOpenedStore)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("failed-open");
    const std::filesystem::path blocked = folder.Path() / "not-a-folder";
    std::ofstream(blocked) << "a file";
    const GUID scene = GUID::Generate();

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        Logger::Log::Info("TerrainRegionBakeTests sink is live");
        GiveSurfaceStores(terrain, blocked, scene);
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
    EXPECT_TRUE(terrain.Tiled->SurfacePages.Planes.empty());
    EXPECT_FALSE(terrain.Tiled->SurfacePages.PinnedLevelsBaked);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "' opened "), 0u) << StoreFailureDetails(blocked, lines);

#ifdef _WIN32
    constexpr int kAlreadyExists = 183; // ERROR_ALREADY_EXISTS: the folder cannot be made in the place of the file
    const std::string reason = std::system_category().message(kAlreadyExists);
#elif defined(_LIBCPP_VERSION)
    const std::string reason = std::generic_category().message(EEXIST);
#else
    const std::string reason = std::generic_category().message(ENOTDIR);
#endif
    const std::string splatWarning = TestLog::FirstLineContaining(lines, "the splat store was not made:");
    const std::string normalWarning = TestLog::FirstLineContaining(lines, "the normal store was not made:");
    EXPECT_NE(splatWarning.find(PathToUtf8(blocked)), std::string::npos) << StoreFailureDetails(blocked, lines);
    EXPECT_NE(splatWarning.find(reason), std::string::npos) << splatWarning;
    EXPECT_NE(normalWarning.find(PathToUtf8(blocked)), std::string::npos) << StoreFailureDetails(blocked, lines);
    EXPECT_NE(normalWarning.find(reason), std::string::npos) << normalWarning;
}

// A cache folder whose session root or session store path exceeds the system limit warns with the path,
// the limit and the fix, and logs no empty "' opened " line.
TEST(TerrainRegionBake, ASessionWhoseCacheFolderIsPastTheSystemLimitWarnsWithThePathTheLimitAndTheFix)
{
#ifdef _WIN32
    constexpr std::size_t kLongestOpenedPath = 32766;
    constexpr std::size_t kNameCharacters = 200;
#else
    constexpr std::size_t kLongestOpenedPath = PATH_MAX - 1;
#endif
    const std::string limitText = " characters, more than the " + std::to_string(kLongestOpenedPath) +
                                  " characters that the file system opens";
    {
        SplatStoreTerrain terrain;
        ASSERT_NE(terrain.Tiled, nullptr);
        ScopedStoreFolder folder("session-root-past-limit");
#ifdef _WIN32
        const std::size_t targetLength = kLongestOpenedPath + 16;
        const std::size_t below = targetLength - folder.Path().native().size();
        const std::size_t names = (below - 2) / (kNameCharacters + 1);
        std::filesystem::path tooLong = folder.Path() / std::string(below - 1 - names * (kNameCharacters + 1), 'p');
        for (std::size_t count = 0; count < names; ++count)
            tooLong /= std::string(kNameCharacters, 'f');
#else
        const std::filesystem::path tooLong = TestUtils::FolderOfLength(folder.Path(), kLongestOpenedPath + 16);
#endif
        UseStoreCache(terrain, tooLong);
        std::vector<std::string> warnings;
        {
            TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
            terrain.System.Update(terrain.World, 1.0f / 60.0f);
            Logger::Log::Flush();
        }
        EXPECT_TRUE(terrain.Tiled->SurfacePages.Planes.empty());
        ASSERT_EQ(warnings.size(), 1u) << StoreFailureDetails(tooLong, warnings);
        EXPECT_NE(warnings[0].find(PathToUtf8(SessionStoreRoot(tooLong))), std::string::npos) << warnings[0];
        EXPECT_NE(warnings[0].find(limitText), std::string::npos) << warnings[0];
        EXPECT_NE(warnings[0].find("shorten the path of the cache folder"), std::string::npos) << warnings[0];
    }
#ifndef _WIN32
    {
        // The session root fits within PATH_MAX - 1, while the lock file beside it does not: the warning
        // reports the lock path, the system limit and the fix.
        SplatStoreTerrain terrain;
        ASSERT_NE(terrain.Tiled, nullptr);
        ScopedStoreFolder folder("session-lock-past-limit");
        constexpr std::size_t kLockHeadroom = 30;
        ASSERT_GT(kLongestOpenedPath, folder.Path().native().size() + kLockHeadroom + 2u);
        const std::filesystem::path lockLimitCache =
            TestUtils::FolderOfLength(folder.Path(), kLongestOpenedPath - kLockHeadroom);
        UseStoreCache(terrain, lockLimitCache);
        std::vector<std::string> warnings;
        {
            TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
            terrain.System.Update(terrain.World, 1.0f / 60.0f);
            Logger::Log::Flush();
        }
        EXPECT_TRUE(terrain.Tiled->SurfacePages.Planes.empty());
        ASSERT_EQ(warnings.size(), 1u) << StoreFailureDetails(lockLimitCache, warnings);
        EXPECT_NE(warnings[0].find(PathToUtf8(SessionStoreRoot(lockLimitCache))), std::string::npos) << warnings[0];
        EXPECT_NE(warnings[0].find(".lock"), std::string::npos) << warnings[0];
        EXPECT_NE(warnings[0].find(limitText), std::string::npos) << warnings[0];
        EXPECT_NE(warnings[0].find("shorten the path of the cache folder"), std::string::npos) << warnings[0];
    }
    {
        // The session root and lock fit within PATH_MAX - 1, while the store files do not: the session
        // opens, every store fails with its path, reason and limit, and Poll logs no "' opened " line.
        SplatStoreTerrain terrain;
        ASSERT_NE(terrain.Tiled, nullptr);
        ScopedStoreFolder folder("session-store-past-limit");
        constexpr std::size_t kHeadroom = 120;
        ASSERT_GT(kLongestOpenedPath, folder.Path().native().size() + kHeadroom + 2u);
        const std::filesystem::path deepCache = TestUtils::FolderOfLength(folder.Path(), kLongestOpenedPath - kHeadroom);
        UseStoreCache(terrain, deepCache);
        std::vector<std::string> lines;
        {
            TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
            Logger::Log::Info("TerrainRegionBakeTests sink is live");
            terrain.System.Update(terrain.World, 1.0f / 60.0f);
            Logger::Log::Flush();
        }
        ASSERT_EQ(TestLog::CountLinesContaining(lines, "sink is live"), 1u);
        EXPECT_TRUE(terrain.Tiled->SurfacePages.Planes.empty());
        EXPECT_EQ(TestLog::CountLinesContaining(lines, "' opened "), 0u) << StoreFailureDetails(deepCache, lines);
        const std::string splatWarning = TestLog::FirstLineContaining(lines, "the splat store was not made:");
        const std::string normalWarning = TestLog::FirstLineContaining(lines, "the normal store was not made:");
        EXPECT_NE(splatWarning.find(PathToUtf8(SessionStoreRoot(deepCache))), std::string::npos)
            << StoreFailureDetails(deepCache, lines);
        EXPECT_NE(splatWarning.find(limitText), std::string::npos) << splatWarning;
        EXPECT_NE(normalWarning.find(PathToUtf8(SessionStoreRoot(deepCache))), std::string::npos)
            << StoreFailureDetails(deepCache, lines);
        EXPECT_NE(normalWarning.find(limitText), std::string::npos) << normalWarning;
    }
#endif
}

// Adds a grass region that clears the grass (density and height 0) in a circle of 20 m at `x`, `z`.
ECS::EntityHandle AddClearingGrassRegion(SplatStoreTerrain& terrain, float32 x, float32 z)
{
    const ECS::EntityHandle region = terrain.World.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Circle;
    volume.Radius = 20.0f;
    volume.Falloff = 0.0f;
    terrain.World.AddComponentImmediate<Components::TerrainModifierVolume>(region, volume);
    Components::TerrainGrassEffect grass{};
    grass.HeightScale = 0.0f;
    grass.DensityScale = 0.0f;
    terrain.World.AddComponentImmediate<Components::TerrainGrassEffect>(region, grass);
    Components::WorldTransform at{};
    at.Position.X = x;
    at.Position.Z = z;
    terrain.World.AddComponentImmediate<Components::WorldTransform>(region, at);
    return region;
}

// The GrassControl store file of `scene` in `directory`, or none.
std::optional<std::filesystem::path> FindGrassStore(const std::filesystem::path& directory, const GUID& scene)
{
    for (const SceneSurfaceStore& store : SceneSurfaceStores(directory, scene))
        if (store.Plane == PageStreaming::PageFieldKind::GrassControl)
            return store.File;
    return std::nullopt;
}

// The last write time of each store in `stores`, in the same order.
std::vector<std::filesystem::file_time_type> StoreWriteTimes(const std::vector<SceneSurfaceStore>& stores)
{
    std::vector<std::filesystem::file_time_type> times;
    for (const SceneSurfaceStore& store : stores)
        times.push_back(std::filesystem::last_write_time(store.File));
    return times;
}

// The density byte of the level-0 grass store sample nearest world `x`, `z`.
uint32 GrassStoreDensity(const std::filesystem::path& file, const TiledTerrainData& tiled, float32 x, float32 z)
{
    PageStreaming::PageStoreReader store;
    if (!store.Open(file, PageStreaming::PageFieldKind::GrassControl).empty())
        return 1000u;
    const float32 spacing = tiled.Config.TileWorldSize / static_cast<float32>(tiled.Config.TileConfig.HeightmapWidth - 1u);
    const uint32 gx = static_cast<uint32>(std::lround((x - tiled.Corner().Float32X()) / spacing));
    const uint32 gz = static_cast<uint32>(std::lround((z - tiled.Corner().Float32Z()) / spacing));
    const uint32 px = gx / PageStreaming::kPageOwnedSamples;
    const uint32 pz = gz / PageStreaming::kPageOwnedSamples;
    std::vector<uint8> page(static_cast<std::size_t>(PageStreaming::kPageSampleCount) * 2u);
    if (!store.ReadPageSamples(PageStreaming::PageAddress{0, 0, px, pz}, page))
        return 1000u;
    const uint32 i = gx - px * PageStreaming::kPageOwnedSamples + 1u;
    const uint32 j = gz - pz * PageStreaming::kPageOwnedSamples + 1u;
    return page[(static_cast<std::size_t>(j) * PageStreaming::kPageStrideSamples + i) * 2u + 1u];
}

// A grass region added after the stores open makes the GrassControl store, which then clears the
// grass in the region. Its move and its removal reach the store. No Splat or Normal page bakes again.
// The terrain has four tiles: the region moves from the center of the first tile to the center of the second.
TEST(TerrainRegionBake, AGrassRegionChangedAfterTheStoresOpenReachesOnlyTheGrassStore)
{
    SplatStoreTerrain terrain(kTwoJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    ScopedStoreFolder folder("grass-regions");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    ASSERT_GT(std::size_t{levels.front().PagesX} * levels.front().PagesZ, TerrainSurfacePageDriver::kPagesAJob)
        << "a plane that one job bakes cannot show too early";
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    const std::vector<SceneSurfaceStore> ground = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(ground.size(), 2u);
    const std::vector<uint64> splat = StorePageHashes(ground[0].File, levels);
    const std::vector<uint64> normal = StorePageHashes(ground[1].File, levels, PageStreaming::PageFieldKind::Normal);
    const float32 nearX = tiled.Corner().Float32X() + tiled.Config.TileWorldSize * 0.5f;
    const float32 nearZ = tiled.Corner().Float32Z() + tiled.Config.TileWorldSize * 0.5f;
    const float32 farX = tiled.Corner().Float32X() + tiled.Config.TileWorldSize * 1.5f;
    const float32 farZ = nearZ;

    const ECS::EntityHandle region = AddClearingGrassRegion(terrain, nearX, nearZ);
    terrain.World.SwapLifecycleEvents();
    // The Splat and Normal planes stay published while the new GrassControl plane bakes; it shows when
    // its level-0 pages are baked.
    bool settled = false;
    for (uint32 frame = 1; frame <= FramesToSettle(levels.front()) && !settled; ++frame)
    {
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        settled = frame > TerrainSurfacePageDriver::kSurfaceSettleFrames &&
                  terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain)) == 0u;
        ASSERT_TRUE(tiled.SurfacePages.PinnedLevelsBaked) << "the add took the planes off screen at frame " << frame;
        if (!settled)
        {
            ASSERT_EQ(tiled.SurfacePages.Planes.size(), 2u) << "a plane changed before the bake ended, frame " << frame;
        }
    }
    ASSERT_TRUE(settled);
    EXPECT_EQ(tiled.SurfacePages.Planes.size(), 3u) << "the baked GrassControl plane is not published";
    std::optional<std::filesystem::path> grass = FindGrassStore(folder.Path(), scene);
    ASSERT_TRUE(grass) << "a grass region added after the open made no GrassControl store";
    EXPECT_EQ(GrassStoreDensity(*grass, tiled, nearX, nearZ), 0u);
    EXPECT_EQ(GrassStoreDensity(*grass, tiled, farX, farZ), 255u);

    terrain.World.GetComponentForWrite<Components::WorldTransform>(region)->Position.X = farX;
    terrain.World.GetComponentForWrite<Components::WorldTransform>(region)->Position.Z = farZ;
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    grass = FindGrassStore(folder.Path(), scene);
    ASSERT_TRUE(grass);
    EXPECT_EQ(GrassStoreDensity(*grass, tiled, nearX, nearZ), 255u) << "the moved region left its old clearing";
    EXPECT_EQ(GrassStoreDensity(*grass, tiled, farX, farZ), 0u) << "the moved region did not clear its new place";

    terrain.World.DestroyEntityImmediate(region);
    terrain.World.SwapLifecycleEvents();
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    EXPECT_FALSE(FindGrassStore(folder.Path(), scene)) << "the last grass region is gone, so its store goes";
    EXPECT_EQ(StorePageHashes(ground[0].File, levels), splat) << "a grass edit baked Splat pages again";
    EXPECT_EQ(StorePageHashes(ground[1].File, levels, PageStreaming::PageFieldKind::Normal), normal)
        << "a grass edit baked Normal pages again";
    EXPECT_EQ(SceneSurfaceStores(folder.Path(), scene), ground);
}

// A play session adds a grass region to a saved one, and Stop removes it. The store that the added
// region patched holds the key of the patch, so the open after Stop bakes it again from the saved
// regions and does not keep the clearing of the play session. The Splat and Normal stores stay.
TEST(TerrainRegionBake, AGrassStorePatchedByARegionThatGoesIsBakedAgainByTheNextOpen)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    ScopedStoreFolder folder("grass-play-session");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    const float32 savedX = tiled.Corner().Float32X() + tiled.Config.TileWorldSize * 0.5f;
    const float32 savedZ = tiled.Corner().Float32Z() + tiled.Config.TileWorldSize * 0.5f;
    const float32 playX = tiled.Corner().Float32X() + tiled.Config.TileWorldSize * 1.5f;
    const float32 playZ = tiled.Corner().Float32Z() + tiled.Config.TileWorldSize * 0.5f;
    AddClearingGrassRegion(terrain, savedX, savedZ);
    terrain.World.SwapLifecycleEvents();
    ASSERT_TRUE(SettleSurfacePages(terrain, 2u * FramesToSettle(levels.front())));
    ASSERT_TRUE(FindGrassStore(folder.Path(), scene));

    const ECS::EntityHandle played = AddClearingGrassRegion(terrain, playX, playZ);
    terrain.World.SwapLifecycleEvents();
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    ASSERT_EQ(GrassStoreDensity(*FindGrassStore(folder.Path(), scene), tiled, playX, playZ), 0u)
        << "the play region did not clear";
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 3u);
    const std::vector<std::filesystem::file_time_type> patched = StoreWriteTimes(stores);

    // Stop: the region goes and the driver opens the stores again, as a fresh editor start does.
    terrain.World.DestroyEntityImmediate(played);
    terrain.World.SwapLifecycleEvents();
    TerrainService::Get().SetHeightPageStoreLocation(HeightPageStoreLocation{});
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    HeightPageStoreLocation cache;
    cache.CacheDirectory = folder.Path();
    TerrainService::Get().SetHeightPageStoreLocation(cache);
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    const std::optional<std::filesystem::path> grass = FindGrassStore(folder.Path(), scene);
    ASSERT_TRUE(grass);
    EXPECT_EQ(GrassStoreDensity(*grass, tiled, playX, playZ), 255u) << "the store kept the play session's clearing";
    EXPECT_EQ(GrassStoreDensity(*grass, tiled, savedX, savedZ), 0u) << "the saved clearing is gone";
    ASSERT_EQ(SceneSurfaceStores(folder.Path(), scene), stores);
    const std::vector<std::filesystem::file_time_type> reopened = StoreWriteTimes(stores);
    for (std::size_t i = 0; i < stores.size(); ++i)
        if (stores[i].Plane == PageStreaming::PageFieldKind::GrassControl)
        {
            EXPECT_NE(reopened[i], patched[i]) << "the open did not bake the grass store again";
        }
        else
        {
            EXPECT_EQ(reopened[i], patched[i]) << "the open baked the " << SurfacePlaneName(stores[i].Plane)
                                              << " store again";
        }
}

struct SurfaceStoreHashes
{
    std::vector<uint64> Splat;
    std::vector<uint64> Normal;
};

// The page hashes of the Splat and Normal stores that the driver bakes for a 2 x 1 SplatStoreTerrain made at
// `heightScale`, once every level-0 page is baked.
SurfaceStoreHashes StoreHashesOfATerrainMadeAt(float32 heightScale)
{
    const ScopedStoreFolder folder("made-at-scale");
    SplatStoreTerrain terrain(2u, 1u, StoreTiles::Full, heightScale);
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(*terrain.Tiled);
    EXPECT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    EXPECT_EQ(stores.size(), 2u);
    if (stores.size() != 2u)
        return {};
    return SurfaceStoreHashes{StorePageHashes(stores[0].File, levels),
                              StorePageHashes(stores[1].File, levels, PageStreaming::PageFieldKind::Normal)};
}

// The surface pages read the terrain component's height scale and its Y origin. A change of either makes the
// stores again under a new key. After a Height Scale edit, the stores hold the pages of a terrain made at the new
// scale: the surface rules' heights and the normals follow the edit.
TEST(TerrainRegionBake, AHeightScaleOrYOriginChangeMakesTheSurfaceStoresAgainUnderANewKey)
{
    const SurfaceStoreHashes madeAtTheEditedScale = StoreHashesOfATerrainMadeAt(2.0f * kTiledHeightScale);
    ASSERT_FALSE(madeAtTheEditedScale.Normal.empty());
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    ScopedStoreFolder folder("height-scale");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    const uint32 kSettleFrames = FramesToSettle(levels.front());
    ASSERT_TRUE(SettleSurfacePages(terrain, kSettleFrames));
    const std::vector<SceneSurfaceStore> opened = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(opened.size(), 2u);
    ASSERT_NE(StorePageHashes(opened[1].File, levels, PageStreaming::PageFieldKind::Normal),
              madeAtTheEditedScale.Normal)
        << "the two height scales give one normal store";

    terrain.World.GetComponentForWrite<Components::Terrain>(terrain.Entity)->HeightScale *= 2.0f;
    ASSERT_TRUE(SettleSurfacePages(terrain, kSettleFrames));
    const std::vector<SceneSurfaceStore> scaled = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(scaled.size(), 2u);
    EXPECT_NE(scaled[0].File, opened[0].File) << "the splat store kept the key of the old height scale";
    EXPECT_NE(scaled[1].File, opened[1].File) << "the normal store kept the key of the old height scale";
    EXPECT_EQ(StorePageHashes(scaled[0].File, levels), madeAtTheEditedScale.Splat)
        << "the splat store is not the store of a terrain made at the new height scale";
    EXPECT_EQ(StorePageHashes(scaled[1].File, levels, PageStreaming::PageFieldKind::Normal), madeAtTheEditedScale.Normal)
        << "the normal store is not the store of a terrain made at the new height scale";

    terrain.World.GetComponentForWrite<Components::WorldTransform>(terrain.Entity)->Position.Y += 50.0f;
    ASSERT_TRUE(SettleSurfacePages(terrain, kSettleFrames));
    const std::vector<SceneSurfaceStore> raised = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(raised.size(), 2u);
    EXPECT_NE(raised[0].File, scaled[0].File) << "the splat store kept the key of the old Y origin";
}

// The dabs of a stroke bake its pages once, at the stroke's settle: the stores hold their pages
// from before the stroke while the dabs come, then the full bake of the painted terrain.
TEST(TerrainRegionBake, AStrokesDabsBakeTheSurfacePagesOnceAtItsSettle)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    ScopedStoreFolder folder("stroke-settle");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 2u);
    const std::vector<uint64> before = StorePageHashes(stores[0].File, levels);

    const ECS::EntityHandle dab = AddCornerPaintDab(terrain);
    terrain.World.SwapLifecycleEvents();
    for (uint32 frame = 0; frame < 2u * TerrainSurfacePageDriver::kSurfaceSettleFrames; ++frame)
    {
        // One dab a frame: the stroke's paint grows.
        terrain.World.GetComponentForWrite<Components::TerrainPaintLayerEffect>(dab)->Strength =
            0.4f + 0.02f * static_cast<float32>(frame);
        const uint64 version = tiled.SurfaceVersion;
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        ASSERT_GT(tiled.SurfaceVersion, version) << "frame " << frame << " published no dab";
        ASSERT_EQ(terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain)), 0u) << "frame " << frame;
    }
    EXPECT_EQ(StorePageHashes(stores[0].File, levels), before) << "a dab baked the store before the settle";

    for (uint32 frame = 1; frame < TerrainSurfacePageDriver::kSurfaceSettleFrames; ++frame)
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
    EXPECT_EQ(StorePageHashes(stores[0].File, levels), before) << "the stroke baked before its settle";
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    EXPECT_EQ(SceneSurfaceStores(folder.Path(), scene), stores) << "a stroke patches the stores in place";
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    JobSystem::WorkStealingThreadPool pool(4);
    TerrainSurfacePageBaker fresh(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                  SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                  GeneratedHeightPages(provider, tiled), &pool);
    const ScopedStoreFolder reference("stroke-settle-full");
    const std::filesystem::path full = reference.Path() / "full.gepage";
    ASSERT_EQ(BakeWholeStore(fresh, tiled, full), "");
    const std::vector<uint64> painted = StorePageHashes(stores[0].File, levels);
    EXPECT_EQ(painted, StorePageHashes(full, levels));
    EXPECT_NE(painted, before);
    RemoveSurfaceStore(full);
}

// Holds every worker of a pool of `workers` workers busy until Release: a job submitted meanwhile
// cannot start. The holds are Background jobs, so they queue after a surface job submitted before
// them, and the constructor returns when that job has ended.
class BusyPool
{
public:
    BusyPool(JobSystem::WorkStealingThreadPool& pool, std::size_t workers)
    {
        for (std::size_t worker = 0; worker < workers; ++worker)
            m_Tasks.push_back(pool.Submit([this] { HoldWorker(); }, JobSystem::JobPriority::Background));
        while (m_Started.load() < workers)
            std::this_thread::yield();
    }
    ~BusyPool() { Release(); }
    BusyPool(const BusyPool&) = delete;
    BusyPool& operator=(const BusyPool&) = delete;

    // Frees the workers; callable from any thread.
    void Unblock() { m_Released.store(true); }

    void Release()
    {
        m_Released.store(true);
        for (JobSystem::TaskHandle& task : m_Tasks)
            task.Wait();
        m_Tasks.clear();
    }

private:
    void HoldWorker()
    {
        ++m_Started;
        while (!m_Released.load())
            std::this_thread::yield();
    }

    std::vector<JobSystem::TaskHandle> m_Tasks;
    std::atomic<std::size_t> m_Started{0};
    std::atomic<bool> m_Released{false};
};

// Waits until `pool`, of `workers` workers, has run every job queued before this call.
void WaitForQueuedJobs(JobSystem::WorkStealingThreadPool& pool, std::size_t workers)
{
    const BusyPool everyWorker(pool, workers);
}

// Updates `terrain`, whose world runs the surface jobs on a pool, until its driver has no page to
// bake and no job, at most 300 s. False when pages stay. The wanted pages bake one job after the
// other, so the time grows with the count of wanted pages.
bool DrainSurfacePages(SplatStoreTerrain& terrain)
{
    JobSystem::WorkStealingThreadPool& pool = *terrain.World.GetJobSystem();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(300);
    for (uint32 frame = 1; std::chrono::steady_clock::now() < deadline; ++frame)
    {
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        if (frame > TerrainSurfacePageDriver::kSurfaceSettleFrames &&
            terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain)) == 0u)
        {
            // A job with no level-0 page, such as the job that opens the stores, can still run. It
            // ends before the holds start, and the next frame takes the pages it queues.
            {
                BusyPool flush(pool, pool.GetWorkerCount());
            }
            terrain.System.Update(terrain.World, 1.0f / 60.0f);
            if (terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain)) == 0u)
                return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

// Updates `terrain` until its driver has `pages` pages to bake, at most twice the settle.
// False when it never has.
bool UpdateUntilPending(SplatStoreTerrain& terrain, std::size_t pages)
{
    for (uint32 frame = 0; frame < 2u * TerrainSurfacePageDriver::kSurfaceSettleFrames; ++frame)
    {
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        if (terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain)) == pages)
            return true;
    }
    return false;
}

// Updates `terrain` until its driver has a page to bake, at most twice the settle. False when it never has.
bool UpdateUntilAnyPending(SplatStoreTerrain& terrain)
{
    for (uint32 frame = 0; frame < 2u * TerrainSurfacePageDriver::kSurfaceSettleFrames; ++frame)
    {
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        if (terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain)) != 0u)
            return true;
    }
    return false;
}

// The settle of a stroke starts a job, and the frame thread bakes no page. Two more edits made while that
// job cannot run settle when the job ends and queue the stroke's pages once: one job bakes them from the
// newest inputs, and the store is the full bake of the last stroke.
TEST(TerrainRegionBake, EditsWhileASurfaceJobRunsSettleIntoOneJobOfTheNewestInputs)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    terrain.World.SetJobSystem(&pool);
    ScopedStoreFolder folder("coalesce");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    ASSERT_TRUE(DrainSurfacePages(terrain));
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(TiledHandleOf(terrain), PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(access, nullptr);
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 2u);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    const std::vector<uint64> before = StorePageHashes(stores[0].File, levels);

    const ECS::EntityHandle dab = AddCornerPaintDab(terrain);
    terrain.World.SwapLifecycleEvents();
    BusyPool busy(pool, kWorkers);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    const TerrainSurfacePageBaker reader(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                         SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                         SurfaceHeightPageFetch{}, nullptr);
    const std::size_t pages = PresentPagesReading(reader, *access, tiled.SurfaceChanged).size();
    ASSERT_GT(pages, 0u);
    ASSERT_TRUE(UpdateUntilPending(terrain, pages)) << "the settle started no job, or baked on the frame thread";
    EXPECT_EQ(StorePageHashes(stores[0].File, levels), before) << "the frame thread baked the stroke";

    // A later edit settles when the job ends: it queues no page while the job runs, and the pages that wait stay once.
    for (const float32 strength : {0.5f, 0.3f})
    {
        terrain.World.GetComponentForWrite<Components::TerrainPaintLayerEffect>(dab)->Strength = strength;
        for (uint32 frame = 0; frame <= 2u * TerrainSurfacePageDriver::kSurfaceSettleFrames; ++frame)
            terrain.System.Update(terrain.World, 1.0f / 60.0f);
        EXPECT_EQ(terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain)), pages)
            << "a settle while the job runs queued pages, or started a second job";
    }
    busy.Release();
    ASSERT_TRUE(DrainSurfacePages(terrain));

    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    TerrainSurfacePageBaker fresh(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                  SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                  GeneratedHeightPages(provider, tiled), &pool);
    const ScopedStoreFolder reference("coalesce-full");
    const std::filesystem::path full = reference.Path() / "full.gepage";
    ASSERT_EQ(BakeWholeStore(fresh, tiled, full), "");
    EXPECT_EQ(StorePageHashes(stores[0].File, levels), StorePageHashes(full, levels))
        << "the store is not the bake of the newest stroke";
    RemoveSurfaceStore(full);
}

// The radius of an AddPaintVolume edit, in tile sides.
constexpr float32 kPaintRadiusInTiles = 0.2f;

// A paint volume of layer 3 on `terrain`, kPaintRadiusInTiles in radius, at `alongX` and `alongZ` of the terrain's
// size from its corner (0.5 and 0.5 is the middle).
ECS::EntityHandle AddPaintVolume(SplatStoreTerrain& terrain, float32 alongX, float32 alongZ)
{
    const TiledTerrainData& tiled = *terrain.Tiled;
    const ECS::EntityHandle paint = terrain.World.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Circle;
    volume.Radius = kPaintRadiusInTiles * tiled.Config.TileWorldSize;
    volume.Falloff = 8.0f;
    terrain.World.AddComponentImmediate<Components::TerrainModifierVolume>(paint, volume);
    Components::TerrainPaintLayerEffect effect{};
    effect.LayerIndex = 3;
    effect.Strength = 0.8f;
    terrain.World.AddComponentImmediate<Components::TerrainPaintLayerEffect>(paint, effect);
    Components::WorldTransform at{};
    at.Position.X = tiled.Corner().Float32X() + alongX * tiled.Config.WorldSizeX;
    at.Position.Z = tiled.Corner().Float32Z() + alongZ * tiled.Config.WorldSizeZ;
    terrain.World.AddComponentImmediate<Components::WorldTransform>(paint, at);
    return paint;
}

// The count of the level-0 pages under an AddPaintVolume edit at `alongX` and `alongZ` that the open splat store of
// `terrain` lacks.
std::size_t AbsentPagesUnderEdit(SplatStoreTerrain& terrain, float32 alongX, float32 alongZ)
{
    const TiledTerrainData& tiled = *terrain.Tiled;
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(TiledHandleOf(terrain), PageStreaming::PageFieldKind::Splat);
    EXPECT_NE(access, nullptr);
    if (!access)
        return 0u;
    const float32 metersASample =
        tiled.Config.TileWorldSize / static_cast<float32>(tiled.Config.TileConfig.HeightmapWidth - 1u);
    const float32 metersAPage = metersASample * static_cast<float32>(PageStreaming::kPageOwnedSamples);
    const float32 radius = kPaintRadiusInTiles * tiled.Config.TileWorldSize;
    const float32 middleX = alongX * tiled.Config.WorldSizeX;
    const float32 middleZ = alongZ * tiled.Config.WorldSizeZ;
    std::size_t absent = 0;
    for (uint32 x = static_cast<uint32>((middleX - radius) / metersAPage);
         x <= static_cast<uint32>((middleX + radius) / metersAPage); ++x)
        for (uint32 z = static_cast<uint32>((middleZ - radius) / metersAPage);
             z <= static_cast<uint32>((middleZ + radius) / metersAPage); ++z)
            absent += access->Fetch(PageStreaming::PageAddress{0, 0, x, z}).Absent ? 1u : 0u;
    return absent;
}

// Updates `terrain`, whose world runs the surface jobs on a pool, until the job that opens its stores has ended, at
// most 300 s. False when it never ends.
bool UpdateUntilStoresOpen(SplatStoreTerrain& terrain)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(300);
    while (std::chrono::steady_clock::now() < deadline)
    {
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        if (terrain.Tiled->SurfacePages.PinnedLevelsBaked)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

// Updates `terrain` for the settle frames of an edit made before the call.
void SettleAnEdit(SplatStoreTerrain& terrain)
{
    for (uint32 frame = 0; frame <= TerrainSurfacePageDriver::kSurfaceSettleFrames + 1u; ++frame)
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
}

// The count of level pages of the splat store of `scene` in `folder` that differ from a full bake of the inputs of
// now.
std::size_t StaleSplatPages(SplatStoreTerrain& terrain, const ScopedStoreFolder& folder, const GUID& scene,
                            JobSystem::WorkStealingThreadPool& pool)
{
    const TiledTerrainData& tiled = *terrain.Tiled;
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    EXPECT_EQ(stores.size(), 2u);
    if (stores.empty())
        return std::numeric_limits<std::size_t>::max();
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    TerrainSurfacePageBaker fresh(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                  SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                  GeneratedHeightPages(provider, tiled), &pool);
    const ScopedStoreFolder reference("stale-splat-full");
    const std::filesystem::path full = reference.Path() / "full.gepage";
    EXPECT_EQ(BakeWholeStore(fresh, tiled, full), "");
    const std::vector<uint64> baked = StorePageHashes(stores[0].File, levels);
    const std::vector<uint64> expected = StorePageHashes(full, levels);
    RemoveSurfaceStore(full);
    EXPECT_EQ(baked.size(), expected.size());
    std::size_t stale = 0;
    for (std::size_t page = 0; page < baked.size() && page < expected.size(); ++page)
        stale += baked[page] != expected[page] ? 1u : 0u;
    return stale;
}

// A paint edit is made over the pages of a job that bakes wanted pages no store holds yet, while the job waits on the
// pool. The edit settles when the job ends, so those pages bake again from the inputs of the settle, and the store is
// the full bake of the painted terrain.
TEST(TerrainRegionBake, AnEditMadeWhileAJobBakesAbsentPagesReachesThosePages)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    SplatStoreTerrain terrain(kThreeJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    terrain.World.SetJobSystem(&pool);
    ScopedStoreFolder folder("settle-over-absent-pages");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    ASSERT_TRUE(UpdateUntilStoresOpen(terrain)) << "the stores never opened";

    // The next job waits behind the held workers: it has taken the inputs of now and bakes pages no store holds.
    BusyPool busy(pool, kWorkers);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    ASSERT_TRUE(UpdateUntilAnyPending(terrain)) << "no wanted page is queued";

    // The first job baked the pages in the middle. The waiting job bakes the pages beside them, under this edit.
    ASSERT_GT(AbsentPagesUnderEdit(terrain, 0.25f, 0.5f), 0u) << "the first job baked the pages under the edit";
    AddPaintVolume(terrain, 0.25f, 0.5f);
    terrain.World.SwapLifecycleEvents();
    SettleAnEdit(terrain);
    busy.Release();
    WaitForQueuedJobs(pool, kWorkers);
    ASSERT_EQ(AbsentPagesUnderEdit(terrain, 0.25f, 0.5f), 0u) << "the waiting job did not bake the pages under the edit";
    ASSERT_TRUE(DrainSurfacePages(terrain));
    EXPECT_EQ(StaleSplatPages(terrain, folder, scene, pool), 0u)
        << "pages that a job baked from the inputs before the edit kept them";
}

// Two paint edits at two places are made while a job of wanted pages waits on the pool. They settle once, when the job
// ends, over the union of their rects, so the pages of both edits bake from the inputs of that settle.
TEST(TerrainRegionBake, TwoEditsMadeWhileAJobBakesAbsentPagesReachThosePages)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    SplatStoreTerrain terrain(kThreeJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    terrain.World.SetJobSystem(&pool);
    ScopedStoreFolder folder("two-settles-over-absent-pages");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    ASSERT_TRUE(UpdateUntilStoresOpen(terrain)) << "the stores never opened";

    // The next job waits behind the held workers: it has taken the inputs of now and bakes pages no store holds.
    BusyPool busy(pool, kWorkers);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    ASSERT_TRUE(UpdateUntilAnyPending(terrain)) << "no wanted page is queued";

    // The first job baked the pages in the middle. The waiting job bakes the pages under both edits.
    constexpr float32 kEdits[] = {0.75f, 0.25f};
    for (const float32 alongX : kEdits)
    {
        ASSERT_GT(AbsentPagesUnderEdit(terrain, alongX, 0.5f), 0u) << "the first job baked the pages under the edit at " << alongX;
        AddPaintVolume(terrain, alongX, 0.5f);
        terrain.World.SwapLifecycleEvents();
        SettleAnEdit(terrain);
    }
    busy.Release();
    WaitForQueuedJobs(pool, kWorkers);
    for (const float32 alongX : kEdits)
        ASSERT_EQ(AbsentPagesUnderEdit(terrain, alongX, 0.5f), 0u)
            << "the waiting job did not bake the pages under the edit at " << alongX;
    ASSERT_TRUE(DrainSurfacePages(terrain));
    EXPECT_EQ(StaleSplatPages(terrain, folder, scene, pool), 0u)
        << "pages that a job baked from the inputs before the edits kept them";
}

// A paint edit is made while a job of wanted pages waits on the pool. When the job ends, the edit settles in the same
// frame, before the next job of wanted pages starts, so the edit's pages bake next.
TEST(TerrainRegionBake, AnEditMadeWhileAJobBakesSettlesBeforeTheNextWantedJob)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    SplatStoreTerrain terrain(kThreeJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    terrain.World.SetJobSystem(&pool);
    ScopedStoreFolder folder("settle-before-wanted-job");
    GiveSurfaceStores(terrain, folder.Path(), GUID::Generate());
    WantEveryLevel0SurfacePage(terrain);
    ASSERT_TRUE(UpdateUntilStoresOpen(terrain)) << "the stores never opened";

    BusyPool busy(pool, kWorkers);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    ASSERT_TRUE(UpdateUntilAnyPending(terrain)) << "no wanted page is queued";
    const TiledTerrainHandle handle = TiledHandleOf(terrain);
    const std::size_t pendingBeforeTheEdit = terrain.System.SurfacePages().PendingPages(handle);
    ASSERT_GT(pendingBeforeTheEdit, TerrainSurfacePageDriver::kPagesAJob);

    AddPaintVolume(terrain, 0.5f, 0.5f);
    terrain.World.SwapLifecycleEvents();
    SettleAnEdit(terrain);
    busy.Release();
    // The held job has ended when the holds start, and the next job cannot run while they hold.
    BusyPool hold(pool, kWorkers);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    EXPECT_GT(terrain.System.SurfacePages().PendingPages(handle),
              pendingBeforeTheEdit - TerrainSurfacePageDriver::kPagesAJob)
        << "the edit waited behind the wanted pages";
    hold.Release();
    EXPECT_TRUE(DrainSurfacePages(terrain));
}

// The cache location clears while the job that publishes a run's stores waits, and a stream still holds
// the splat store's access. The publish opens a reader in that access. When the job ends, the driver
// closes the access, so the next open keeps the store and the next edit patches it.
TEST(TerrainRegionBake, AStoreThatAJobPublishesAfterTheCacheLocationClearsIsPatchedByTheNextOpen)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    SplatStoreTerrain terrain(3u, 3u, StoreTiles::None);
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("publish-after-clear");
    const GUID scene = GUID::Generate();
    const TiledTerrainHandle handle = TiledHandleOf(terrain);
    GiveSurfaceStores(terrain, folder.Path(), scene);
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 2u);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> streamAccess =
        terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(streamAccess, nullptr);
    // The highest camera over a corner that wants a page below the pinned levels: the run is one job,
    // and that job publishes the stores.
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(*terrain.Tiled);
    const float32 side = static_cast<float32>(levels.front().SamplesX);
    for (float32 height = side * 100.0f; height > 1.0f && WantedBelowPinnedCount(terrain) == 0u; height *= 0.5f)
        RequestSurfacePages(terrain, Mathematics::Vector3{0.0f, height, 0.0f}, kSurfaceViewFov);
    ASSERT_GT(WantedBelowPinnedCount(terrain), 0u);
    ASSERT_LE(WantedBelowPinnedCount(terrain), TerrainSurfacePageDriver::kPagesAJob);

    terrain.World.SetJobSystem(&pool);
    {
        BusyPool busy(pool, kWorkers);
        ASSERT_TRUE(UpdateUntilAnyPending(terrain)) << "the wanted pages started no job";
        TerrainService::Get().SetHeightPageStoreLocation(HeightPageStoreLocation{});
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
    }
    {
        // The publish job is queued before the holds, so it has ended when the constructor returns.
        BusyPool flush(pool, kWorkers);
    }
    ASSERT_EQ(SceneSurfaceStores(folder.Path(), scene), stores) << "the run did not publish the stores";

    HeightPageStoreLocation cache;
    cache.CacheDirectory = folder.Path();
    TerrainService::Get().SetHeightPageStoreLocation(cache);
    ASSERT_TRUE(DrainSurfacePages(terrain)) << "the stores did not open again";
    ASSERT_EQ(SceneSurfaceStores(folder.Path(), scene), stores) << "the open did not keep the stores";
    const std::vector<uint64> opened = StorePageHashes(stores[0].File, levels);
    AddCornerPaintDab(terrain);
    terrain.World.SwapLifecycleEvents();
    ASSERT_TRUE(UpdateUntilAnyPending(terrain)) << "the edit after the open queued no page";
    ASSERT_TRUE(DrainSurfacePages(terrain));
    EXPECT_NE(StorePageHashes(stores[0].File, levels), opened) << "the edit after the open did not patch the store";
}

// A run of the cold open keeps the stores open between its jobs. When the terrain closes, a job
// publishes the stores off the frame thread; the splat store holds the run's pages as the full bake
// has them, and no temporary file stays.
TEST(TerrainRegionBake, AStoreThatARunHoldsOpenIsPublishedWhenItsTerrainCloses)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    SplatStoreTerrain terrain(kThreeJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    ScopedStoreFolder folder("close");
    const GUID scene = GUID::Generate();
    const TiledTerrainHandle handle = TiledHandleOf(terrain);
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 2u);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    ASSERT_GT(WantedBelowPinnedCount(terrain), 2u * TerrainSurfacePageDriver::kPagesAJob);
    const std::vector<uint64> opened = StorePageHashes(stores[0].File, levels);

    terrain.World.SetJobSystem(&pool);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    {
        // The first job of the run is queued before the holds, so it has ended when the constructor returns.
        BusyPool busy(pool, kWorkers);
        EXPECT_FALSE(std::filesystem::exists(stores[0].File)) << "the first job of the run published the store";
        terrain.World.DestroyEntityImmediate(terrain.Entity);
        terrain.World.SwapLifecycleEvents();
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        EXPECT_FALSE(std::filesystem::exists(stores[0].File)) << "the frame thread published the splat store";
        EXPECT_FALSE(std::filesystem::exists(stores[1].File)) << "the frame thread published the normal store";
    }
    {
        // The close job is queued before the holds, so it has ended when the constructor returns.
        BusyPool flush(pool, kWorkers);
    }
    ASSERT_TRUE(std::filesystem::exists(stores[0].File)) << "the closed terrain left its splat store open";
    ASSERT_TRUE(std::filesystem::exists(stores[1].File)) << "the closed terrain left its normal store open";
    for (uint32 frame = 0; frame < 3u; ++frame)
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
    EXPECT_EQ(terrain.System.SurfacePages().PendingPages(handle), 0u) << "the driver still holds the terrain";

    // The pages that the run baked: absent at the open, present at the close. The pinned level is the
    // finest level whose every page the open made.
    const std::vector<uint64> closed = StorePageHashes(stores[0].File, levels);
    std::vector<PageStreaming::PageAddress> baked;
    std::vector<std::size_t> bakedIndices;
    uint32 pinned = static_cast<uint32>(levels.size());
    for (uint32 level = 0, page = 0; level < levels.size(); ++level)
    {
        bool whole = true;
        for (uint32 z = 0; z < levels[level].PagesZ; ++z)
            for (uint32 x = 0; x < levels[level].PagesX; ++x, ++page)
            {
                whole = whole && opened[page] != 0u;
                if (opened[page] != 0u || closed[page] == 0u)
                    continue;
                baked.push_back(PageStreaming::PageAddress{0, static_cast<uint8>(level), x, z});
                bakedIndices.push_back(page);
            }
        if (whole && pinned == levels.size())
            pinned = level;
    }
    ASSERT_EQ(baked.size(), TerrainSurfacePageDriver::kPagesAJob) << "the published store lost the run's pages";
    // A run bakes a coarse page direct while its finer pages are absent, so the reference is a direct bake
    // of the same pages into a store made from the same pinned level, not the whole bake.
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    TerrainSurfacePageBaker direct(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                   SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                   GeneratedHeightPages(provider, tiled), &pool);
    const ScopedStoreFolder reference("close-direct");
    const std::filesystem::path full = reference.Path() / "direct.gepage";
    ASSERT_EQ(direct.CreateStore(full, 7u, pinned), "");
    ASSERT_EQ(direct.BakePages(full, baked), "");
    ASSERT_EQ(direct.Finish(), "");
    const std::vector<uint64> directHashes = StorePageHashes(full, levels);
    for (const std::size_t page : bakedIndices)
        EXPECT_EQ(closed[page], directHashes[page]) << "page " << page;
    std::size_t temporaries = 0;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder.Path()))
        if (entry.path().extension() == ".tmp")
            ++temporaries;
    EXPECT_EQ(temporaries, 0u) << "a temporary store file stayed";
    RemoveSurfaceStore(full);
}

// The submit of a surface bake job, the job and the take of its result each have a profile scope, in the
// frame that runs each.
TEST(TerrainRegionBake, ASurfaceBakeJobsSubmitRunAndTakeHaveProfileScopesInTheirFrames)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("profile-scopes");
    GiveSurfaceStores(terrain, folder.Path(), GUID::Generate());
    terrain.World.SetJobSystem(&pool);

    TerrainTests::BeginProfiledFrame();
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    const TerrainTests::ProfiledFrame quiet = TerrainTests::EndProfiledFrame();
    EXPECT_EQ(TerrainTests::FindScope(quiet, "Terrain.SurfacePages.Submit"), nullptr)
        << "a frame with no wanted page submits no job";

    WantEveryLevel0SurfacePage(terrain);
    ASSERT_GT(WantedBelowPinnedCount(terrain), 0u);
    std::optional<BusyPool> busy;
    busy.emplace(pool, kWorkers);
    TerrainTests::BeginProfiledFrame();
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    const TerrainTests::ProfiledFrame submitted = TerrainTests::EndProfiledFrame();
    const Profiling::CpuProfiler::Sample* submit = TerrainTests::FindScope(submitted, "Terrain.SurfacePages.Submit");
    ASSERT_NE(submit, nullptr) << "the wanted pages started no job";
    EXPECT_EQ(submit->offMainCount, 0u) << "the update runs on the test's main thread";
    EXPECT_EQ(TerrainTests::FindScope(submitted, "Terrain.SurfacePages.Bake"), nullptr) << "the held pool ran the job";
    EXPECT_EQ(TerrainTests::FindScope(submitted, "Terrain.SurfacePages.Complete"), nullptr)
        << "the frame took a job that had not run";

    TerrainTests::BeginProfiledFrame();
    busy.reset();
    {
        // The surface job is queued before the holds, so it has ended when the constructor returns.
        BusyPool flush(pool, kWorkers);
    }
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    const TerrainTests::ProfiledFrame taken = TerrainTests::EndProfiledFrame();
    const Profiling::CpuProfiler::Sample* bake = TerrainTests::FindScope(taken, "Terrain.SurfacePages.Bake");
    ASSERT_NE(bake, nullptr) << "the job did not bake";
    EXPECT_EQ(bake->offMainCount, bake->count) << "the job ran on the pool";
    const Profiling::CpuProfiler::Sample* complete = TerrainTests::FindScope(taken, "Terrain.SurfacePages.Complete");
    ASSERT_NE(complete, nullptr) << "the update did not take the finished job";
    EXPECT_EQ(complete->offMainCount, 0u);
}

// A run whose wanted pages go before it ends (the view moves away mid-run) still ends with a job that
// publishes the stores: no store stays open with no job to publish it.
TEST(TerrainRegionBake, ARunWhoseWantedPagesGoEndsWithAJobThatPublishesTheStores)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    SplatStoreTerrain terrain(3u, 3u, StoreTiles::None);
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("wanted-go");
    const GUID scene = GUID::Generate();
    const TiledTerrainHandle handle = TiledHandleOf(terrain);
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 2u);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(access, nullptr);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(*terrain.Tiled);
    const uint32 pinned = OpenedPinnedLevel(*access, levels);
    ASSERT_GT(WantedBelowPinnedCount(terrain), TerrainSurfacePageDriver::kPagesAJob);

    terrain.World.SetJobSystem(&pool);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    {
        // The run's first job is queued before the holds, so it has ended when the constructor returns.
        BusyPool first(pool, kWorkers);
    }
    ASSERT_FALSE(std::filesystem::exists(stores[0].File)) << "the run's first job published the store";
    // A camera far above the terrain wants only pages of the pinned levels, which the stores hold.
    const PageStreaming::PageStoreLevel& level0 = levels.front();
    RequestSurfacePages(terrain,
                        Mathematics::Vector3{static_cast<float32>(level0.SamplesX) * 0.5f, 1.0e6f,
                                             static_cast<float32>(level0.SamplesZ) * 0.5f},
                        kSurfaceViewFov);
    ASSERT_TRUE(WantedBelow(terrain, pinned).empty()) << "the far view wants a page below the pinned levels";
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    {
        // The publish job is queued before the holds, so it has ended when the constructor returns.
        BusyPool flush(pool, kWorkers);
    }
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    EXPECT_EQ(terrain.System.SurfacePages().PendingPages(handle), 0u);
    EXPECT_TRUE(std::filesystem::exists(stores[0].File)) << "the run left the splat store open";
    EXPECT_TRUE(std::filesystem::exists(stores[1].File)) << "the run left the normal store open";
}

// A job bakes from the snapshot of its settle. The stroke's pages take two jobs; when the live rules
// change before the second job runs, the store that the second job publishes holds the bake of the old rules.
TEST(TerrainRegionBake, ASurfaceJobBakesFromItsSnapshotWhenTheLiveRulesChange)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    SplatStoreTerrain terrain(kTwoJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    terrain.World.SetJobSystem(&pool);
    ScopedStoreFolder folder("snapshot-rules");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    ASSERT_TRUE(DrainSurfacePages(terrain));
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(TiledHandleOf(terrain), PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(access, nullptr);
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 2u);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    const ScopedStoreFolder reference("snapshot-rules-full");
    const std::filesystem::path full = reference.Path() / "full.gepage";

    const ECS::EntityHandle stroke = AddPaintVolume(terrain, 0.5f, 0.5f);
    terrain.World.GetComponentForWrite<Components::TerrainModifierVolume>(stroke)->Radius = 270.0f;
    terrain.World.SwapLifecycleEvents();
    BusyPool busy(pool, kWorkers);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    std::vector<uint64> firstRules;
    {
        TerrainSurfacePageBaker fresh(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                      SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                      GeneratedHeightPages(provider, tiled), nullptr);
        ASSERT_EQ(BakeWholeStore(fresh, tiled, full), "");
        firstRules = StorePageHashes(full, levels);
    }
    const TerrainSurfacePageBaker reader(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                         SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                         SurfaceHeightPageFetch{}, nullptr);
    const std::vector<PageStreaming::PageAddress> strokePages =
        PresentPagesReading(reader, *access, tiled.SurfaceChanged);
    const std::size_t pages = strokePages.size();
    // A coarse page only filters its finer pages, so the second job reads the rules when it holds a level-0 page.
    ASSERT_GT(std::ranges::count(strokePages, 0u, &PageStreaming::PageAddress::Level),
              static_cast<std::ptrdiff_t>(TerrainSurfacePageDriver::kPagesAJob))
        << "the stroke's level-0 pages fit in one job";
    ASSERT_LE(pages, 2u * TerrainSurfacePageDriver::kPagesAJob) << "the stroke takes more than two jobs";
    ASSERT_TRUE(UpdateUntilPending(terrain, pages)) << "the settle started no job";

    // The first job is queued before the holds, so it has run when the constructor returns; the next
    // frame starts the second job from the same snapshot, and the second job waits.
    busy.Release();
    BusyPool second(pool, kWorkers);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    ASSERT_EQ(terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain)),
              pages - TerrainSurfacePageDriver::kPagesAJob) << "the stroke's second job did not start";
    terrain.World.GetComponentForWrite<Components::TerrainSurfaceRulesEffect>(terrain.Rules)->Rules[0].Conditions[0].Max =
        0.4f;
    for (uint32 frame = 0; frame < 3u * TerrainSurfacePageDriver::kSurfaceSettleFrames; ++frame)
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
    std::vector<uint64> secondRules;
    {
        TerrainSurfacePageBaker fresh(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                      SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                      GeneratedHeightPages(provider, tiled), nullptr);
        ASSERT_EQ(BakeWholeStore(fresh, tiled, full), "");
        secondRules = StorePageHashes(full, levels);
    }
    ASSERT_NE(firstRules, secondRules) << "the rules change left the splat unchanged";

    second.Release();
    // The second job ends the stroke's run and publishes the store; the job of the rules change waits.
    BusyPool after(pool, kWorkers);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    ASSERT_TRUE(std::filesystem::exists(stores[0].File)) << "the stroke's last job did not publish the store";
    EXPECT_EQ(StorePageHashes(stores[0].File, levels), firstRules) << "the job read the live rules, not its snapshot";
    after.Release();
    ASSERT_TRUE(DrainSurfacePages(terrain));
    RemoveSurfaceStore(full);
}

// The frame thread never waits for a surface job. With every worker held, the frames of a cold open
// and a settle return and make no store. Once the workers are free, the stroke queues the present pages
// that read it; a view that wants every level-0 page then makes the stores as the full bakes of the painted terrain.
TEST(TerrainRegionBake, TheFrameThreadNeverWaitsForASurfaceJob)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    terrain.World.SetJobSystem(&pool);
    ScopedStoreFolder folder("never-waits");
    const GUID scene = GUID::Generate();

    // A frame that waited for the job would wait until the watchdog frees the workers.
    constexpr auto kWatchdog = std::chrono::seconds(60);
    BusyPool busy(pool, kWorkers);
    std::promise<void> done;
    const std::future<void> finished = done.get_future();
    JobSystem::WorkStealingThreadPool watchdogPool(1);
    JobSystem::TaskHandle watchdog = watchdogPool.Submit([&busy, &finished, kWatchdog] {
        if (finished.wait_for(kWatchdog) == std::future_status::timeout)
            busy.Unblock();
    });
    const auto start = std::chrono::steady_clock::now();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    AddCornerPaintDab(terrain);
    terrain.World.SwapLifecycleEvents();
    for (uint32 frame = 0; frame < 3u * TerrainSurfacePageDriver::kSurfaceSettleFrames; ++frame)
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
    const bool storesBeforeRelease = !SceneSurfaceStores(folder.Path(), scene).empty();
    const TerrainSurfacePageBaker reader(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                         SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                         SurfaceHeightPageFetch{}, nullptr);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    done.set_value();
    watchdog.Wait();
    EXPECT_LT(elapsed, kWatchdog) << "a frame waited for a surface job";
    EXPECT_FALSE(storesBeforeRelease) << "the frame thread made the stores";
    EXPECT_EQ(terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain)), 0u)
        << "the stroke queued pages before the open job ended";

    busy.Release();
    {
        BusyPool flush(pool, kWorkers); // the open job has ended
    }
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(TiledHandleOf(terrain), PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(access, nullptr);
    const std::size_t stroked = PresentPagesReading(reader, *access, tiled.SurfaceChanged).size();
    ASSERT_GT(stroked, 0u) << "the open made no pinned page that reads the stroke";
    ASSERT_TRUE(UpdateUntilPending(terrain, stroked)) << "the stroke's pages are not queued after the open job";
    WantEveryLevel0SurfacePage(terrain);
    ASSERT_TRUE(DrainSurfacePages(terrain));
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 2u);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    for (const SceneSurfaceStore& store : stores)
    {
        TerrainSurfacePageBaker fresh(terrain.SurfaceSnapshot(), store.Plane,
                                      SurfaceAccess(tiled, store.Plane), GeneratedHeightPages(provider, tiled), &pool);
        const ScopedStoreFolder reference("never-waits-full");
        const std::filesystem::path full = reference.Path() / "full.gepage";
        ASSERT_EQ(BakeWholeStore(fresh, tiled, full), "");
        EXPECT_EQ(StorePageHashes(store.File, levels, store.Plane), StorePageHashes(full, levels, store.Plane))
            << SurfacePlaneName(store.Plane) << " store";
        RemoveSurfaceStore(full);
    }
}

namespace
{

// Every page of `levels`, nearest first by page column and row.
std::vector<PageStreaming::PageWant> EverySurfacePage(std::span<const PageStreaming::PageStoreLevel> levels)
{
    std::vector<PageStreaming::PageWant> wanted;
    for (uint32 level = 0; level < levels.size(); ++level)
        for (uint32 z = 0; z < levels[level].PagesZ; ++z)
            for (uint32 x = 0; x < levels[level].PagesX; ++x)
                wanted.push_back({PageStreaming::PageAddress{0, static_cast<uint8>(level), x, z},
                                  static_cast<float32>(x + z), false});
    return wanted;
}

// Updates `residency` until stream `stream` has uploaded `count` pages of `level` of `wanted`, taking
// each frame's uploads into `uploaded`, at most 30 s.
void UpdateUntilUploaded(PageStreaming::PageResidencyManager& residency, uint64& frame,
                         PageStreaming::Test::UploadedPages& uploaded, uint32 stream,
                         std::span<const PageStreaming::PageWant> wanted, uint32 level, std::size_t count)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (uploaded.Count(stream, wanted, level) < count && std::chrono::steady_clock::now() < deadline)
    {
        residency.Update(++frame, 1.0f / 60.0f, false);
        uploaded.Take(residency);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// The loaded bytes of page `address` of the store at `file`.
std::vector<uint8> PublishedPayload(const std::filesystem::path& file, const PageStreaming::PageAddress& address)
{
    PageStreaming::PageStoreReader store;
    EXPECT_EQ(store.Open(file, PageStreaming::PageFieldKind::Splat), "");
    ByteBuffer stored;
    std::vector<uint8> payload;
    EXPECT_TRUE(store.ReadPageBytes(address, stored) && store.DecodePayload(address, stored, payload));
    return payload;
}

// Page `address` of `access`, read on a worker of `pool`.
PageStreaming::PageFetchOutcome FetchOnWorker(JobSystem::WorkStealingThreadPool& pool,
                                              const PageStreaming::PageStoreAccess& access,
                                              const PageStreaming::PageAddress& address)
{
    PageStreaming::PageFetchOutcome outcome;
    pool.Submit([&] { outcome = access.Fetch(address); }, JobSystem::JobPriority::Background).Wait();
    return outcome;
}

} // namespace

// A stream over the splat store of a terrain reads the pages of a run's first job (the coarsest level
// below the pinned levels) before the run ends. After the run, a stream configured before it reads every page of the published store
// through the same store access. No stream is configured again.
TEST(TerrainRegionBake, ASurfacePageBakedMidRunIsReadByItsStreamBeforeTheRunEndsWithNoConfigure)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    JobSystem::WorkStealingThreadPool readers(1);
    SplatStoreTerrain terrain(kThreeJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    ScopedStoreFolder folder("live-read");
    const GUID scene = GUID::Generate();
    const TiledTerrainHandle handle = TiledHandleOf(terrain);
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(access, nullptr);
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 2u);
    const std::filesystem::path splat =
        stores[0].Plane == PageStreaming::PageFieldKind::Splat ? stores[0].File : stores[1].File;
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    const std::vector<PageStreaming::PageWant> wanted = EverySurfacePage(levels);
    const std::size_t level0 = static_cast<std::size_t>(levels.front().PagesX) * levels.front().PagesZ;
    ASSERT_GT(level0, 2u * TerrainSurfacePageDriver::kPagesAJob);
    const uint32 firstLevel = OpenedPinnedLevel(*access, levels) - 1u;
    ASSERT_GE(static_cast<std::size_t>(levels[firstLevel].PagesX) * levels[firstLevel].PagesZ,
              TerrainSurfacePageDriver::kPagesAJob);

    PageStreaming::PageResidencyBudget budget;
    budget.CpuBytes = 1ull << 30;
    FileSystem::FileReadQueue reads(readers);
    PageStreaming::PageResidencyManager residency(&reads, budget);
    residency.ConfigureField(0, 2u * static_cast<uint32>(wanted.size()), 2, 0.0f);
    residency.Configure(0, 0, PageStreaming::PageSource{nullptr, nullptr, {access}});
    residency.Configure(1, 0, PageStreaming::PageSource{nullptr, nullptr, {access}});
    residency.Request(0, wanted);
    residency.Request(1, {});
    uint64 frame = 0;
    PageStreaming::Test::UploadedPages uploaded(0);
    const uint32 top = static_cast<uint32>(levels.size()) - 1u;
    const std::size_t topPages = static_cast<std::size_t>(levels[top].PagesX) * levels[top].PagesZ;
    UpdateUntilUploaded(residency, frame, uploaded, 0, wanted, top, topPages);
    ASSERT_EQ(uploaded.Count(0, wanted, top), topPages)
        << "the published pinned levels did not load";
    ASSERT_EQ(uploaded.Count(0, wanted, firstLevel), 0u) << "a page of the first job's level loaded before the run";

    terrain.World.SetJobSystem(&pool);
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    {
        // The run's first job is queued before the holds, so it has ended when the constructor
        // returns; the holds keep the run from going on.
        BusyPool busy(pool, kWorkers);
        UpdateUntilUploaded(residency, frame, uploaded, 0, wanted, firstLevel, TerrainSurfacePageDriver::kPagesAJob);
        EXPECT_EQ(uploaded.Count(0, wanted, firstLevel), TerrainSurfacePageDriver::kPagesAJob)
            << "the first job's pages did not load while the run was open";
        EXPECT_GT(terrain.System.SurfacePages().PendingPages(handle), 0u) << "the run ended";
        EXPECT_FALSE(std::filesystem::exists(splat)) << "the run published the store";
    }
    ASSERT_TRUE(DrainSurfacePages(terrain));
    ASSERT_TRUE(std::filesystem::exists(splat));
    EXPECT_EQ(terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Splat), access)
        << "the run gave the plane another store access";
    UpdateUntilUploaded(residency, frame, uploaded, 0, wanted, 0u, level0);
    ASSERT_EQ(uploaded.Count(0, wanted, 0u), level0) << "a page baked in the run did not load";
    for (const PageStreaming::PageWant& want : wanted)
        if (want.Address.Level == 0u)
        {
            EXPECT_EQ(*uploaded.Find(0, want.Address), PublishedPayload(splat, want.Address))
                << "level-0 page " << want.Address.X << "," << want.Address.Z;
        }

    residency.Request(1, wanted);
    UpdateUntilUploaded(residency, frame, uploaded, 1, wanted, 0u, level0);
    for (const PageStreaming::PageWant& want : wanted)
    {
        const std::vector<uint8>* bytes = uploaded.Find(1, want.Address);
        ASSERT_NE(bytes, nullptr);
        EXPECT_EQ(*bytes, PublishedPayload(splat, want.Address))
            << "level " << int(want.Address.Level) << " page " << want.Address.X << "," << want.Address.Z;
    }
    readers.Shutdown();
}

// The driver goes away while a job of a run waits for a worker and a stream reads the store. The
// stream's store access stays readable, the job bakes and publishes its pages, and the stream reads them.
TEST(TerrainRegionBake, ASurfaceStoreAccessOutlivesItsDriverAndReadsTheRunItsLastJobPublishes)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    JobSystem::WorkStealingThreadPool readers(1);
    auto terrain = std::make_unique<SplatStoreTerrain>(3u, 3u, StoreTiles::None);
    ASSERT_NE(terrain->Tiled, nullptr);
    ScopedStoreFolder folder("live-read-outlives");
    const GUID scene = GUID::Generate();
    const TiledTerrainHandle handle = TiledHandleOf(*terrain);
    GiveSurfaceStores(*terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(*terrain);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain->System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(access, nullptr);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(*terrain->Tiled);
    const std::vector<PageStreaming::PageWant> wanted = EverySurfacePage(levels);
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 2u);
    const std::filesystem::path splat =
        stores[0].Plane == PageStreaming::PageFieldKind::Splat ? stores[0].File : stores[1].File;
    // The run bakes the coarsest level first: its first job bakes the whole level below the pinned
    // levels, and its second job the next finer level.
    const uint32 firstLevel = OpenedPinnedLevel(*access, levels) - 1u;
    ASSERT_GT(firstLevel, 0u);
    ASSERT_EQ(static_cast<std::size_t>(levels[firstLevel].PagesX) * levels[firstLevel].PagesZ,
              TerrainSurfacePageDriver::kPagesAJob);

    PageStreaming::PageResidencyBudget budget;
    budget.CpuBytes = 1ull << 30;
    FileSystem::FileReadQueue reads(readers);
    PageStreaming::PageResidencyManager residency(&reads, budget);
    residency.ConfigureField(0, static_cast<uint32>(wanted.size()), 2, 0.0f);
    residency.Configure(0, 0, PageStreaming::PageSource{nullptr, nullptr, {access}});
    residency.Request(0, wanted);
    uint64 frame = 0;
    PageStreaming::Test::UploadedPages uploaded(0);

    terrain->World.SetJobSystem(&pool);
    terrain->System.Update(terrain->World, 1.0f / 60.0f);
    {
        BusyPool first(pool, kWorkers); // the run's first job has ended
    }
    {
        BusyPool busy(pool, kWorkers);
        terrain->System.Update(terrain->World, 1.0f / 60.0f); // takes the first job, queues the second
        ASSERT_GT(terrain->System.SurfacePages().PendingPages(handle), 0u);
        residency.Update(++frame, 1.0f / 60.0f, false); // reads start
        uploaded.Take(residency);
        terrain.reset();
        residency.Update(++frame, 1.0f / 60.0f, false);
        uploaded.Take(residency);
    }
    {
        BusyPool flush(pool, kWorkers); // the second job has run and let its stores go
    }
    // The job lets its stores go once it has run, which can be just after the flush.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!std::filesystem::exists(splat) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_TRUE(std::filesystem::exists(splat)) << "the job of the driver that went away did not publish the store";
    for (const uint32 level : {firstLevel, firstLevel - 1u})
    {
        UpdateUntilUploaded(residency, frame, uploaded, 0, wanted, level, TerrainSurfacePageDriver::kPagesAJob);
        EXPECT_EQ(uploaded.Count(0, wanted, level), TerrainSurfacePageDriver::kPagesAJob)
            << "the stream did not read the pages of the run's job at level " << level;
    }
    for (const PageStreaming::PageWant& want : wanted)
        if (const std::vector<uint8>* bytes = want.Address.Level + 1u >= firstLevel && want.Address.Level <= firstLevel
                                                  ? uploaded.Find(0, want.Address)
                                                  : nullptr)
        {
            EXPECT_EQ(*bytes, PublishedPayload(splat, want.Address))
                << "level " << int(want.Address.Level) << " page " << want.Address.X << "," << want.Address.Z;
        }
    std::size_t temporaries = 0;
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(folder.Path()))
        if (entry.path().extension() == ".tmp")
            ++temporaries;
    EXPECT_EQ(temporaries, 0u) << "a temporary store file stayed";
    readers.Shutdown();
}

// A plane that loses its store (the ground write turned off: the Color store's key is 0) closes its
// store access before its file is deleted. A read of the access on a worker finds every page absent,
// with no error, and the driver gives the plane no access.
TEST(TerrainRegionBake, ASurfacePlaneThatLosesItsStoreClosesItsAccessBeforeTheFileIsDeleted)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("lost-plane");
    const GUID scene = GUID::Generate();
    const TiledTerrainHandle handle = TiledHandleOf(terrain);
    Components::TerrainGrass grass{};
    grass.GroundDarkening = 0.6f;
    terrain.World.AddComponentImmediate<Components::TerrainGrass>(terrain.Entity, grass);
    terrain.World.SwapLifecycleEvents();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Color);
    ASSERT_NE(access, nullptr);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(*terrain.Tiled);
    const PageStreaming::PageAddress top{0, static_cast<uint8>(levels.size() - 1u), 0, 0};
    JobSystem::WorkStealingThreadPool readers(1);
    ASSERT_NE(FetchOnWorker(readers, *access, top).Bytes, nullptr) << "the Color store's pinned page did not read";

    // The run publishes the Color store into its access, then the open job deletes the store.
    terrain.World.GetComponentForWrite<Components::TerrainGrass>(terrain.Entity)->GroundDarkening = 0.0f;
    for (uint32 frame = 0; frame <= 2u * TerrainSurfacePageDriver::kSurfaceSettleFrames &&
                           terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Color);
         ++frame)
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
    ASSERT_EQ(terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Color), nullptr);
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    EXPECT_EQ(stores.size(), 2u);
    EXPECT_TRUE(std::none_of(stores.begin(), stores.end(), [](const SceneSurfaceStore& store) {
        return store.Plane == PageStreaming::PageFieldKind::Color;
    })) << "the Color store stayed on disk";
    const PageStreaming::PageFetchOutcome outcome = FetchOnWorker(readers, *access, top);
    EXPECT_TRUE(outcome.Absent) << "the access of the deleted Color store read a page";
    EXPECT_EQ(outcome.Bytes, nullptr);
    EXPECT_TRUE(outcome.Error.empty()) << outcome.Error;
    readers.Shutdown();
}

// The driver publishes a terrain's plane store accesses, baked once it took the job that opens them;
// without stores or before that bake the terrain is not surface-paged. Its surface stream uploads one
// page of every plane into one slot, each plane's bytes in PageFieldKind order.
TEST(TerrainRegionBake, ASurfaceStreamUploadsEveryPlaneOfAPageIntoOneSlotOnceItsPinnedLevelsAreBaked)
{
    JobSystem::WorkStealingThreadPool readers(1);
    ScopedStoreFolder folder("surface-stream");
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    TerrainHeightSourceInputs height;
    height.ModifiersPending = false;
    height.GeneratedBase = true;
    height.PagesOnLattice = true;
    height.GpuReadsPages = true;
    ASSERT_TRUE(TerrainHeightIsPaged(height));
    EXPECT_FALSE(TerrainSurfaceIsPaged(height, tiled.SurfacePages)) << "a terrain without stores is surface-paged";

    GiveSurfaceStores(terrain, folder.Path(), GUID::Generate());
    const TerrainSurfacePageSource& source = tiled.SurfacePages;
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    ASSERT_EQ(source.Planes.size(), 2u);
    ASSERT_TRUE(source.PinnedLevelsBaked) << "the open job was taken, its pinned levels are not published";
    ASSERT_TRUE(TerrainSurfaceIsPaged(height, source));
    TerrainSurfacePageSource opening = source;
    opening.PinnedLevelsBaked = false;
    EXPECT_FALSE(TerrainSurfaceIsPaged(height, opening)) << "surface-paged before its pinned levels are baked";
    EXPECT_EQ(source.PlaneMask, 0b11u) << "the splat and normal planes";

    FileSystem::FileReadQueue reads(readers);
    TerrainPages pages(&reads, kDesktopHeightPages, DesktopSurfacePageProfile());
    uint64 frame = 0;
    pages.Update(frame++, 1.0f / 60.0f, false, 2u); // configures the fields
    const std::span<const PageStreaming::PageStoreLevel> levels = source.Planes.front()->Levels();
    SurfacePagedRequest request;
    request.Terrain = 1u;
    request.Source = &source;
    request.Shape.LatticeSizeX = static_cast<float32>(levels.front().SamplesX - 1u);
    request.Shape.LatticeSizeZ = static_cast<float32>(levels.front().SamplesZ - 1u);
    request.Shape.SamplesX = levels.front().SamplesX;
    request.Shape.SamplesZ = levels.front().SamplesZ;
    request.Shape.MaxHeight = 1.0f;
    // Far from the terrain: only the pinned levels are wanted.
    const PageRequestCamera camera{Mathematics::WorldPosition{0.0, 1.0e6, 0.0}, {}, 0.0f, false};
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, kSurfacePageTargetPixels);
    const uint32 top = static_cast<uint32>(levels.size()) - 1u;
    const std::size_t topPages = static_cast<std::size_t>(levels[top].PagesX) * levels[top].PagesZ;
    std::size_t topUploads = 0;
    std::size_t uploads = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    // A child page's load can land in a later drain than the top page's, so run until both uploaded.
    while ((topUploads < topPages || uploads == topUploads) && std::chrono::steady_clock::now() < deadline)
    {
        pages.Surface().Request(request, std::span(&camera, 1), view);
        pages.Update(frame++, 1.0f / 60.0f, false, 2u);
        const PageStreaming::PageCache& cache = pages.Residency().FieldCache(kSurfacePageField);
        for (const SurfacePageUpload& upload : pages.Surface().Uploads())
        {
            const auto slot = std::ranges::find(cache.Uploads(), upload.Slot, &PageStreaming::PageUploadRequest::Slot);
            ASSERT_NE(slot, cache.Uploads().end()) << "an upload names no slot the cache assigned";
            const PageStreaming::PageAddress address = slot->Page.Address;
            std::vector<uint8> expected;
            for (const std::shared_ptr<const PageStreaming::PageStoreAccess>& plane : source.Planes)
            {
                const PageStreaming::PageFetchOutcome outcome = plane->Fetch(address);
                ASSERT_NE(outcome.Bytes, nullptr) << "level " << int(address.Level) << " is not in a plane";
                expected.insert(expected.end(), outcome.Bytes->begin(), outcome.Bytes->end());
            }
            EXPECT_EQ(upload.PlaneMask, source.PlaneMask);
            EXPECT_EQ(upload.Bytes, expected) << "level " << int(address.Level) << " page " << address.X << ","
                                              << address.Z;
            topUploads += address.Level == top ? 1u : 0u;
            ++uploads;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(topUploads, topPages) << "the top level did not upload";
    EXPECT_GT(uploads, topUploads) << "only the top level uploaded";

    // get_terrain_stats lists the surface stream with its wanted and resident pages per level.
    std::vector<PageStreamCounts> streams;
    pages.StreamCounts(streams);
    const auto surface = std::ranges::find(streams, true, &PageStreamCounts::Surface);
    ASSERT_NE(surface, streams.end()) << "the surface stream is not counted";
    EXPECT_EQ(surface->Label, "terrain 1");
    ASSERT_EQ(surface->Levels.size(), levels.size());
    EXPECT_EQ(surface->Levels[top].Wanted, topPages);
    EXPECT_EQ(surface->Levels[top].Resident, topPages);
    readers.Shutdown();
}

// A grass region added to a streaming surface adds the GrassControl plane to its stream. Each resident
// page stays in its slot and is rewritten there with every plane; the shaders read the old planes
// until the last resident page holds the new one.
TEST(TerrainRegionBake, AGrassPlaneAddedToAStreamingSurfaceRewritesItsResidentPagesInTheirSlots)
{
    JobSystem::WorkStealingThreadPool readers(1);
    ScopedStoreFolder folder("surface-planes");
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    GiveSurfaceStores(terrain, folder.Path(), GUID::Generate());
    const std::vector<PageStreaming::PageStoreLevel> lattice = TileLatticeLevels(tiled);
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(lattice.front())));
    const TerrainSurfacePageSource& source = tiled.SurfacePages;
    ASSERT_EQ(source.Planes.size(), 2u);
    const uint32 oldMask = source.PlaneMask;

    FileSystem::FileReadQueue reads(readers);
    TerrainPages pages(&reads, kDesktopHeightPages, DesktopSurfacePageProfile());
    uint64 frame = 0;
    pages.Update(frame++, 1.0f / 60.0f, false, 2u);
    const std::span<const PageStreaming::PageStoreLevel> levels = source.Planes.front()->Levels();
    SurfacePagedRequest request;
    request.Terrain = 1u;
    request.Source = &source;
    request.Shape.LatticeSizeX = static_cast<float32>(levels.front().SamplesX - 1u);
    request.Shape.LatticeSizeZ = static_cast<float32>(levels.front().SamplesZ - 1u);
    request.Shape.SamplesX = levels.front().SamplesX;
    request.Shape.SamplesZ = levels.front().SamplesZ;
    request.Shape.MaxHeight = 1.0f;
    const PageRequestCamera camera{Mathematics::WorldPosition{0.0, 1.0e6, 0.0}, {}, 0.0f, false};
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, kSurfacePageTargetPixels);
    const PageStreaming::PageCache& cache = pages.Residency().FieldCache(kSurfacePageField);
    const uint32 top = static_cast<uint32>(levels.size()) - 1u;
    const std::size_t topPages = static_cast<std::size_t>(levels[top].PagesX) * levels[top].PagesZ;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    std::size_t topResident = 0;
    while (topResident < topPages && std::chrono::steady_clock::now() < deadline)
    {
        pages.Surface().Request(request, std::span(&camera, 1), view);
        pages.Update(frame++, 1.0f / 60.0f, false, 2u);
        topResident = static_cast<std::size_t>(std::ranges::count_if(
            cache.Resident(), [top](const PageStreaming::CachedPage& page) { return page.Address.Level == top; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(topResident, topPages) << "the top level is not resident";
    std::vector<std::pair<PageStreaming::PageAddress, uint32>> slots;
    for (const PageStreaming::CachedPage& page : cache.Resident())
        slots.emplace_back(page.Address, cache.SlotOf(page));

    AddClearingGrassRegion(terrain, tiled.Corner().Float32X() + tiled.Config.TileWorldSize * 0.5f,
                           tiled.Corner().Float32Z() + tiled.Config.TileWorldSize * 0.5f);
    terrain.World.SwapLifecycleEvents();
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(lattice.front())));
    ASSERT_EQ(source.Planes.size(), 3u);
    const uint32 newMask = source.PlaneMask;
    ASSERT_EQ(newMask & oldMask, oldMask);
    ASSERT_NE(newMask, oldMask);

    std::vector<bool> rewritten(slots.size(), false);
    std::size_t rewrites = 0;
    uint32 shown = 0;
    while (rewrites < slots.size() && std::chrono::steady_clock::now() < deadline)
    {
        pages.Surface().Request(request, std::span(&camera, 1), view);
        pages.Update(frame++, 1.0f / 60.0f, false, 2u);
        for (const SurfacePageUpload& upload : pages.Surface().Uploads())
        {
            EXPECT_EQ(upload.PlaneMask, newMask) << "a page uploads without the new plane";
            const auto assigned =
                std::ranges::find(cache.Uploads(), upload.Slot, &PageStreaming::PageUploadRequest::Slot);
            ASSERT_NE(assigned, cache.Uploads().end());
            const auto kept = std::ranges::find(slots, assigned->Page.Address,
                                                &std::pair<PageStreaming::PageAddress, uint32>::first);
            if (kept == slots.end())
                continue;
            EXPECT_EQ(kept->second, upload.Slot) << "a resident page left its slot";
            const std::size_t index = static_cast<std::size_t>(kept - slots.begin());
            rewrites += rewritten[index] ? 0u : 1u;
            rewritten[index] = true;
        }
        ASSERT_NE(pages.Surface().PackedTable(1u, shown), nullptr);
        if (rewrites < slots.size())
        {
            ASSERT_EQ(shown, oldMask) << "the new plane shows before every resident page holds it";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(rewrites, slots.size()) << "a resident page was not rewritten with the new plane";
    EXPECT_EQ(shown, newMask) << "the new plane does not show once every resident page holds it";
    readers.Shutdown();
}

namespace
{

// A surface stream of its own over the stores of a terrain, for a camera at the terrain's middle that wants every
// level-0 page (WantEveryLevel0SurfacePage asks the driver for the same pages). It keeps the bytes of each page
// that a frame rewrote in its slot.
struct Level0SurfaceStream
{
    explicit Level0SurfaceStream(const TiledTerrainData& tiled)
        : Request(SurfaceRequestOf(tiled))
        , Camera(SurfaceCameraAt(TerrainMiddleEye(TileLatticeLevels(tiled).front())))
    {
    }
    ~Level0SurfaceStream() { Readers.Shutdown(); }

    // One frame of the stream. Adds each page that the frame rewrote in its slot to Rewritten, with its bytes.
    void Update()
    {
        Pages.Surface().Request(Request, std::span(&Camera, 1), View);
        Pages.Update(Frame++, 1.0f / 60.0f, false, 2u);
        const PageStreaming::PageCache& cache = Pages.Residency().FieldCache(kSurfacePageField);
        for (const PageStreaming::PageRewrite& rewrite : cache.Rewrites())
        {
            const auto upload = std::ranges::find(Pages.Surface().Uploads(), cache.SlotOf(rewrite.Page),
                                                  &SurfacePageUpload::Slot);
            ASSERT_NE(upload, Pages.Surface().Uploads().end()) << "a rewrite has no upload";
            Rewritten.InsertOrAssign(rewrite.Page.Address, upload->Bytes);
        }
    }

    // Updates the stream until every page it wants is resident and no page waits for its rewrite. False after 30 s.
    bool Settle()
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (std::chrono::steady_clock::now() < deadline)
        {
            Update();
            const PageStreaming::PageCache& cache = Pages.Residency().FieldCache(kSurfacePageField);
            if (!cache.Resident().empty() &&
                cache.ResidentCount() == Pages.Surface().WantedPages(Request.Terrain).size() &&
                !Pages.Residency().Refreshing(cache.Resident().front().Stream))
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    // True when page `address` holds a slot.
    bool Holds(const PageStreaming::PageAddress& address) const
    {
        const PageStreaming::PageCache& cache = Pages.Residency().FieldCache(kSurfacePageField);
        return std::ranges::find(cache.Resident(), address, &PageStreaming::CachedPage::Address) !=
               cache.Resident().end();
    }

    JobSystem::WorkStealingThreadPool Readers{1};
    FileSystem::FileReadQueue Reads{Readers};
    TerrainPages Pages{&Reads, kDesktopHeightPages, DesktopSurfacePageProfile()};
    SurfacePagedRequest Request;
    PageRequestCamera Camera;
    const PageLevelView View = MakePageLevelView(kPageLevelReferenceRows, kEveryLevel0Fov, kSurfacePageTargetPixels);
    uint64 Frame = 0;
    FlatMap<PageStreaming::PageAddress, std::vector<uint8>> Rewritten;
};

// The bytes a surface stream uploads for page `address` of `source`: each plane's page, in the order of the planes.
std::vector<uint8> SurfaceSlotBytes(const TerrainSurfacePageSource& source, const PageStreaming::PageAddress& address)
{
    std::vector<uint8> bytes;
    for (const std::shared_ptr<const PageStreaming::PageStoreAccess>& plane : source.Planes)
        if (const std::shared_ptr<const std::vector<uint8>> page = plane->Fetch(address).Bytes)
            bytes.insert(bytes.end(), page->begin(), page->end());
    return bytes;
}

// Gives `terrain` its surface stores with every level-0 page baked, and makes every page that `stream` wants resident.
void SettleEveryLevel0SurfacePage(SplatStoreTerrain& terrain, const std::filesystem::path& folder,
                                  Level0SurfaceStream& stream)
{
    GiveSurfaceStores(terrain, folder, GUID::Generate());
    WantEveryLevel0SurfacePage(terrain);
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(TileLatticeLevels(*terrain.Tiled).front())));
    ASSERT_TRUE(stream.Settle()) << "the stream did not make its wanted pages resident";
}

// Settles the unbaked corner stroke of `terrain`, then `stream`. The page under the corner is rewritten with changed
// `plane` bytes, each rewrite holds the stores' bytes, and no level-0 page two pages or more away is rewritten.
void ExpectTheCornerStrokeRewritesTheResidentPagesThatReadIt(SplatStoreTerrain& terrain, Level0SurfaceStream& stream,
                                                            PageStreaming::PageFieldKind plane)
{
    TiledTerrainData& tiled = *terrain.Tiled;
    const std::shared_ptr<const PageStreaming::PageStoreAccess> access =
        terrain.System.SurfacePages().SurfaceStore(TiledHandleOf(terrain), plane);
    ASSERT_NE(access, nullptr) << "the terrain has no " << SurfacePlaneName(plane) << " store";
    const uint32 corner = tiled.Config.TileConfig.HeightmapWidth - 1u;
    const PageStreaming::PageAddress under{0, 0, corner / PageStreaming::kPageOwnedSamples,
                                           corner / PageStreaming::kPageOwnedSamples};
    const std::shared_ptr<const std::vector<uint8>> before = access->Fetch(under).Bytes;
    ASSERT_NE(before, nullptr);
    ASSERT_TRUE(stream.Holds(under)) << "the page under the stroke is not resident";
    stream.Rewritten.Clear();

    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(TileLatticeLevels(tiled).front())));
    const PageStreaming::PageSampleRect stroke = tiled.SurfaceChanged;
    ASSERT_LT(stroke.Width(), PageStreaming::kPageOwnedSamples) << "the stroke's rect is wider than a page";
    ASSERT_LT(stroke.Height(), PageStreaming::kPageOwnedSamples) << "the stroke's rect is deeper than a page";
    const std::shared_ptr<const std::vector<uint8>> after = access->Fetch(under).Bytes;
    ASSERT_NE(after, nullptr);
    EXPECT_NE(*after, *before) << "the stroke did not change the " << SurfacePlaneName(plane) << " page under it";
    ASSERT_TRUE(stream.Settle()) << "a resident page was not rewritten";

    EXPECT_TRUE(stream.Rewritten.Contains(under)) << "the page under the stroke was not rewritten";
    for (const auto& [address, bytes] : stream.Rewritten)
    {
        EXPECT_EQ(bytes, SurfaceSlotBytes(tiled.SurfacePages, address))
            << "level " << int(address.Level) << " page " << address.X << "," << address.Z
            << " was rewritten with bytes that are not the stores'";
    }
    std::size_t far = 0;
    for (const PageStreaming::CachedPage& page : stream.Pages.Residency().FieldCache(kSurfacePageField).Resident())
    {
        if (page.Address.Level != 0u ||
            PageStreaming::PageReadsLevel0Rect(page.Address, stroke, 2u * PageStreaming::kPageOwnedSamples))
            continue;
        ++far;
        EXPECT_FALSE(stream.Rewritten.Contains(page.Address))
            << "level-0 page " << page.Address.X << "," << page.Address.Z << " far from the stroke was rewritten";
    }
    EXPECT_GT(far, 0u) << "the test needs resident pages far from the stroke";
}

} // namespace

// A paint stroke on a terrain whose level-0 surface pages are resident: at its settle, the resident pages that read
// its rect reload and are rewritten in their slots with the new Splat bytes. A page far from the stroke stays as it is.
TEST(TerrainRegionBake, APaintStrokeRewritesTheResidentSplatPagesThatReadIt)
{
    SplatStoreTerrain terrain(kTwoJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("stroke-resident-splat");
    Level0SurfaceStream stream(*terrain.Tiled);
    SettleEveryLevel0SurfacePage(terrain, folder.Path(), stream);
    ASSERT_FALSE(HasFatalFailure());

    AddCornerPaintDab(terrain);
    terrain.World.SwapLifecycleEvents();
    ExpectTheCornerStrokeRewritesTheResidentPagesThatReadIt(terrain, stream, PageStreaming::PageFieldKind::Splat);
}

// A sculpt stroke (a flatten under the corner) on a terrain whose level-0 surface pages are resident: at its settle,
// the resident pages that read its rect are rewritten in their slots with the new Normal bytes.
TEST(TerrainRegionBake, ASculptStrokeRewritesTheResidentNormalPagesThatReadIt)
{
    SplatStoreTerrain terrain(kTwoJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("stroke-resident-normal");
    Level0SurfaceStream stream(*terrain.Tiled);
    SettleEveryLevel0SurfacePage(terrain, folder.Path(), stream);
    ASSERT_FALSE(HasFatalFailure());

    constexpr float32 kRaisedHeight = 2.0f * kTiledHeightScale;
    constexpr float32 kRadius = 30.0f;
    const TerrainCorner& corner = terrain.Tiled->Corner();
    CreateFlattenModifier(terrain.World, corner.Float32X() + terrain.Tiled->Config.TileWorldSize,
                          corner.Float32Z() + terrain.Tiled->Config.TileWorldSize, kRaisedHeight, kRadius);
    terrain.World.SwapLifecycleEvents();
    ExpectTheCornerStrokeRewritesTheResidentPagesThatReadIt(terrain, stream, PageStreaming::PageFieldKind::Normal);
}

// A paint stroke on a terrain with the ground write on, whose level-0 surface pages are resident: at its settle, the
// resident pages that read its rect are rewritten in their slots with the new Color bytes, which compose the new splat.
TEST(TerrainRegionBake, APaintStrokeRewritesTheResidentColorPagesThatReadIt)
{
    SplatStoreTerrain terrain(kTwoJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    ScopedStoreFolder folder("stroke-resident-color");
    // The grass grows on layer 1, which the rules give the corner. The dab's layer 3 takes the grass's dominance
    // there, so the ground write leaves the ground under the dab.
    Components::TerrainGrass grass{};
    grass.GroundDarkening = 0.6f;
    grass.LayerIndex = 1;
    terrain.World.AddComponentImmediate<Components::TerrainGrass>(terrain.Entity, grass);
    terrain.World.SwapLifecycleEvents();
    Level0SurfaceStream stream(*terrain.Tiled);
    SettleEveryLevel0SurfacePage(terrain, folder.Path(), stream);
    ASSERT_FALSE(HasFatalFailure());
    ASSERT_EQ(terrain.Tiled->SurfacePages.Planes.size(), 3u) << "the ground write made no Color store";

    AddCornerPaintDab(terrain);
    terrain.World.SwapLifecycleEvents();
    ExpectTheCornerStrokeRewritesTheResidentPagesThatReadIt(terrain, stream, PageStreaming::PageFieldKind::Color);
}

namespace
{

// Streams surface pages inline and records each slot's uploaded bytes and rewrite counts.
struct SurfaceReloadTracker
{
    SurfaceReloadTracker(const TiledTerrainData& tiled, float32 verticalFov)
        : Request(SurfaceRequestOf(tiled))
        , View(MakePageLevelView(kPageLevelReferenceRows, verticalFov, kSurfacePageTargetPixels))
    {
        Stream.Update(Frame++, 1.0f / 60.0f, false, 2u);
    }

    // Pumps inline frames for `camera` until uploads, loads and refreshes settle.
    void Pump(const PageRequestCamera& camera, bool countRewrites)
    {
        for (uint32 step = 0; step < 64u; ++step)
        {
            Stream.Surface().Request(Request, std::span(&camera, 1), View);
            Stream.Update(Frame++, 1.0f / 60.0f, false, 2u);
            const PageStreaming::PageCache& cache = Stream.Residency().FieldCache(kSurfacePageField);
            for (const PageStreaming::PageUploadRequest& upload : cache.Uploads())
            {
                const auto found = std::ranges::find(Stream.Surface().Uploads(), upload.Slot, &SurfacePageUpload::Slot);
                ASSERT_NE(found, Stream.Surface().Uploads().end()) << "an upload has no surface payload";
                const bool isRewrite =
                    std::ranges::any_of(cache.Rewrites(), [&upload](const PageStreaming::PageRewrite& rewrite) {
                        return rewrite.Page == upload.Page;
                    });
                if (isRewrite && countRewrites)
                {
                    ++TotalRewrites;
                    if (upload.Page.Address.Level == 0u)
                        ++Level0Rewrites;
                    const std::vector<uint8>* previous = SlotBytes.Find(upload.Page.Address);
                    if (previous != nullptr && *previous == found->Bytes)
                        ++UnchangedRewrites;
                    else
                        ++ChangedRewrites;
                }
                SlotBytes.InsertOrAssign(upload.Page.Address, found->Bytes);
            }
            if (cache.Uploads().empty() && Stream.Residency().LoadsStartedThisFrame() == 0u &&
                !cache.Resident().empty() && !Stream.Residency().Refreshing(cache.Resident().front().Stream))
                break;
        }
    }

    TerrainPages Stream{nullptr, kDesktopHeightPages, DesktopSurfacePageProfile()};
    SurfacePagedRequest Request;
    PageLevelView View;
    uint64 Frame = 0;
    FlatMap<PageStreaming::PageAddress, std::vector<uint8>> SlotBytes;
    uint64 TotalRewrites = 0;
    uint64 UnchangedRewrites = 0;
    uint64 ChangedRewrites = 0;
    uint64 Level0Rewrites = 0;
};

} // namespace

// Baking newly wanted level-0 surface pages after a camera jump reloads only the resident coarser pages whose stored
// bytes actually changed, never untouched resident level-0 pages or resident pages whose bytes stayed identical.
TEST(TerrainRegionBake, ASurfaceBakeReloadsOnlyTheResidentPagesWhoseBytesChanged)
{
    JobSystem::WorkStealingThreadPool pool(4);
    SplatStoreTerrain terrain(3u, 3u, StoreTiles::None);
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    terrain.World.SetJobSystem(&pool);
    ScopedStoreFolder folder("bake-only-changed-reloads");
    GiveSurfaceStores(terrain, folder.Path(), GUID::Generate());
    ASSERT_TRUE(DrainSurfacePages(terrain));
    ASSERT_EQ(tiled.SurfacePages.Planes.size(), 2u);

    const PageStreaming::PageStoreLevel level0 = TileLatticeLevels(tiled).front();
    const float32 extentX = static_cast<float32>(level0.SamplesX);
    const float32 extentZ = static_cast<float32>(level0.SamplesZ);
    SurfaceReloadTracker tracker(tiled, kWideSurfaceViewFov);

    // Phase 1: camera near one corner settles all pinned coarse pages plus a subset of level-0 pages.
    const Mathematics::Vector3 startEye{0.15f * extentX, 1.0f, 0.15f * extentZ};
    RequestSurfacePages(terrain, startEye, kWideSurfaceViewFov);
    const PageRequestCamera startCamera = SurfaceCameraAt(startEye);
    const std::size_t startWantedLevel0 = WantedBelow(terrain, 1u).size();
    ASSERT_GT(startWantedLevel0, 0u) << "the start camera wanted no level-0 page";
    ASSERT_LT(startWantedLevel0, static_cast<std::size_t>(level0.PagesX) * level0.PagesZ)
        << "the start camera already wanted every level-0 page";
    ASSERT_TRUE(DrainSurfacePages(terrain));
    tracker.Pump(startCamera, /*countRewrites=*/false);
    ASSERT_FALSE(HasFatalFailure());
    const uint32 residentBeforeJump = tracker.Stream.Residency().FieldCache(kSurfacePageField).ResidentCount();
    ASSERT_GT(residentBeforeJump, startWantedLevel0) << "no coarse page became resident";
    ASSERT_EQ(residentBeforeJump, tracker.Stream.Surface().WantedPages(tracker.Request.Terrain).size())
        << "a page that the start camera wants did not become resident";

    // Phase 2: camera jumps to the opposite corner, queuing new level-0 pages across multiple bake jobs.
    const Mathematics::Vector3 jumpEye{0.85f * extentX, 1.0f, 0.85f * extentZ};
    RequestSurfacePages(terrain, jumpEye, kWideSurfaceViewFov);
    const PageRequestCamera jumpCamera = SurfaceCameraAt(jumpEye);
    const TiledTerrainHandle handle = TiledHandleOf(terrain);
    uint32 jobsRun = 0;
    bool drained = false;
    constexpr uint32 kMaxBakeSteps = 512u;
    for (uint32 step = 0; step < kMaxBakeSteps; ++step)
    {
        const std::size_t pendingBefore = terrain.System.SurfacePages().PendingPages(handle);
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        {
            BusyPool waitForJob(pool, 4);
        }
        const std::size_t pendingAfter = terrain.System.SurfacePages().PendingPages(handle);
        if (pendingBefore > 0u || pendingAfter > 0u)
            ++jobsRun;
        tracker.Pump(jumpCamera, /*countRewrites=*/true);
        ASSERT_FALSE(HasFatalFailure());
        if (step > 0u && pendingBefore == 0u && pendingAfter == 0u)
        {
            drained = true;
            break;
        }
    }
    ASSERT_TRUE(drained) << "the camera-jump surface bake jobs did not drain within " << kMaxBakeSteps << " steps";

    RecordProperty("JobsRun", std::to_string(jobsRun));
    RecordProperty("TotalRewrites", std::to_string(tracker.TotalRewrites));
    RecordProperty("ChangedRewrites", std::to_string(tracker.ChangedRewrites));
    RecordProperty("UnchangedRewrites", std::to_string(tracker.UnchangedRewrites));
    RecordProperty("Level0Rewrites", std::to_string(tracker.Level0Rewrites));

    ASSERT_GE(jobsRun, 3u) << "the camera jump did not run multiple bake jobs";
    EXPECT_GT(tracker.ChangedRewrites, 0u)
        << "positive control: refiltered coarse pages whose bytes changed did not reload";
    EXPECT_EQ(tracker.UnchangedRewrites, 0u) << "resident pages reloaded with byte-identical payloads";
    EXPECT_EQ(tracker.Level0Rewrites, 0u) << "already-resident level-0 pages reloaded while baking newly wanted pages";

    // Positive control: every resident page holds the exact bytes of the settled stores.
    for (const PageStreaming::CachedPage& resident : tracker.Stream.Residency().FieldCache(kSurfacePageField).Resident())
    {
        const std::vector<uint8>* held = tracker.SlotBytes.Find(resident.Address);
        ASSERT_NE(held, nullptr) << "resident page has no recorded upload";
        EXPECT_EQ(*held, SurfaceSlotBytes(tiled.SurfacePages, resident.Address))
            << "level " << int(resident.Address.Level) << " page " << resident.Address.X << "," << resident.Address.Z
            << " does not match the settled store";
    }
}

// A multi-plane surface bake job commits its planes only after every plane of the job finishes baking,
// so when the first plane's commit is observed, every page it baked is already readable in the other planes.
TEST(TerrainRegionBake, AMultiPlaneSurfaceBakeJobCommitsItsPlanesTogether)
{
    JobSystem::WorkStealingThreadPool pool(2);
    SplatStoreTerrain terrain(kTwoJobTiles);
    ASSERT_NE(terrain.Tiled, nullptr);
    terrain.World.SetJobSystem(&pool);
    ScopedStoreFolder folder("multi-plane-commit-together");
    GiveSurfaceStores(terrain, folder.Path(), GUID::Generate());
    ASSERT_TRUE(DrainSurfacePages(terrain));

    const TiledTerrainHandle handle = TiledHandleOf(terrain);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> splat =
        terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Splat);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> normal =
        terrain.System.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Normal);
    ASSERT_NE(splat, nullptr);
    ASSERT_NE(normal, nullptr);
    const uint64 splatBefore = splat->Version();

    WantEveryLevel0SurfacePage(terrain);
    terrain.System.Update(terrain.World, 1.0f / 60.0f); // submits the first bake job

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(300);
    while (splat->Version() == splatBefore && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_NE(splat->Version(), splatBefore) << "the first bake job did not commit the splat store";

    std::vector<PageStreaming::PageAddress> committed;
    bool whole = false;
    splat->ReadableSince(splatBefore, committed, whole);
    std::size_t level0Committed = 0;
    for (const PageStreaming::PageAddress& page : committed)
    {
        if (page.Level != 0u)
            continue;
        ++level0Committed;
        const PageStreaming::PageFetchOutcome normalPage = normal->Fetch(page);
        EXPECT_NE(normalPage.Bytes, nullptr)
            << "splat committed level-0 page (" << page.X << ", " << page.Z << ") before normal finished baking it";
    }
    EXPECT_EQ(level0Committed, TerrainSurfacePageDriver::kPagesAJob);
    ASSERT_TRUE(DrainSurfacePages(terrain));
}

// A stroke that settles while the job that opens kept stores waits for a worker bakes after the
// open: it queues the kept pages that read it when the open has read them, and the open drops none.
// The stroke comes after the frame that starts the open, so the stores keep the key they were opened under.
TEST(TerrainRegionBake, AStrokeThatSettlesWhileKeptStoresOpenBakesAfterTheOpen)
{
    constexpr std::size_t kWorkers = 2;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    terrain.World.SetJobSystem(&pool);
    ScopedStoreFolder folder("stroke-during-open");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    ASSERT_TRUE(DrainSurfacePages(terrain));
    const std::vector<SceneSurfaceStore> stores = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(stores.size(), 2u);

    // The driver forgets the stores, then opens them again: they are current, so they are kept.
    TerrainService::Get().SetHeightPageStoreLocation(HeightPageStoreLocation{});
    terrain.System.Update(terrain.World, 1.0f / 60.0f);
    HeightPageStoreLocation cache;
    cache.CacheDirectory = folder.Path();
    TerrainService::Get().SetHeightPageStoreLocation(cache);
    {
        BusyPool busy(pool, kWorkers);
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        AddCornerPaintDab(terrain);
        terrain.World.SwapLifecycleEvents();
        for (uint32 frame = 0; frame < 3u * TerrainSurfacePageDriver::kSurfaceSettleFrames; ++frame)
            terrain.System.Update(terrain.World, 1.0f / 60.0f);
        EXPECT_EQ(terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain)), 0u)
            << "the stroke queued pages before the open read the kept pages";
    }
    ASSERT_TRUE(DrainSurfacePages(terrain));
    EXPECT_EQ(SceneSurfaceStores(folder.Path(), scene), stores) << "the stores were not kept";

    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(tiled));
    TerrainSurfacePageBaker fresh(terrain.SurfaceSnapshot(), PageStreaming::PageFieldKind::Splat,
                                  SurfaceAccess(tiled, PageStreaming::PageFieldKind::Splat),
                                  GeneratedHeightPages(provider, tiled), &pool);
    const ScopedStoreFolder reference("stroke-during-open-full");
    const std::filesystem::path full = reference.Path() / "full.gepage";
    ASSERT_EQ(BakeWholeStore(fresh, tiled, full), "");
    EXPECT_EQ(StorePageHashes(stores[0].File, levels), StorePageHashes(full, levels))
        << "the open dropped the stroke's pages";
    RemoveSurfaceStore(full);
}

// A drag of a global rule changes the whole surface on every preview bake. The stores keep their
// names while the drag holds and through the settle frames, then are made again once.
TEST(TerrainRegionBake, ARuleDragMakesTheSurfaceStoresAgainOnceAtItsSettle)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    ScopedStoreFolder folder("rule-drag");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    const std::vector<SceneSurfaceStore> opened = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(opened.size(), 2u);

    TerrainService& service = TerrainService::Get();
    service.SetInteractiveModifierEdit(TerrainService::InteractiveEditSource::InspectorDrag, true);
    constexpr uint32 kDragFrames = 6;
    for (uint32 frame = 0; frame < kDragFrames; ++frame)
    {
        terrain.World.GetComponentForWrite<Components::TerrainSurfaceRulesEffect>(terrain.Rules)->Rules[0].Conditions[0].Max =
            0.8f - 0.02f * static_cast<float32>(frame + 1u);
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        ASSERT_EQ(SceneSurfaceStores(folder.Path(), scene), opened) << "drag frame " << frame << " made the stores again";
    }
    service.SetInteractiveModifierEdit(TerrainService::InteractiveEditSource::InspectorDrag, false);
    for (uint32 frame = 0; frame + 1u < TerrainSurfacePageDriver::kSurfaceSettleFrames; ++frame)
    {
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        ASSERT_EQ(SceneSurfaceStores(folder.Path(), scene), opened) << "settle frame " << frame;
    }
    // The release frame may publish the drag's last bake: the settle counts from it.
    std::vector<SceneSurfaceStore> settled = opened;
    for (uint32 frame = 0; frame < 2u && settled == opened; ++frame)
    {
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        settled = SceneSurfaceStores(folder.Path(), scene);
    }
    ASSERT_EQ(settled.size(), 2u);
    EXPECT_NE(settled[0].File, opened[0].File) << "the settle did not make the splat store under the new rule";
    // The frame that made the stores queued every wanted page below their pinned level; the next frame bakes them.
    const std::size_t pending = terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain));
    ASSERT_GT(pending, 0u) << "the new stores queued no wanted page";
    EXPECT_EQ(pending, WantedBelowPinnedCount(terrain));
}

// A publish of the whole surface under an unchanged key makes the stores again at its settle, with
// every wanted page below the pinned level to bake. A ground write turned on adds the Color store at its settle.
TEST(TerrainRegionBake, AWholeSurfacePublishOrAGroundWriteMakesTheSurfaceStoresAgainAtItsSettle)
{
    SplatStoreTerrain terrain;
    ASSERT_NE(terrain.Tiled, nullptr);
    TiledTerrainData& tiled = *terrain.Tiled;
    ScopedStoreFolder folder("whole-surface");
    const GUID scene = GUID::Generate();
    GiveSurfaceStores(terrain, folder.Path(), scene);
    WantEveryLevel0SurfacePage(terrain);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(tiled);
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    const std::vector<SceneSurfaceStore> opened = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(opened.size(), 2u);

    const uint32 interior = tiled.Config.TileConfig.HeightmapWidth - 1u;
    tiled.SurfaceChanged = PageStreaming::PageSampleRect{0u, 0u, tiled.Config.TilesPerAxisX * interior,
                                                         tiled.Config.TilesPerAxisZ * interior};
    tiled.SurfaceChangedPlanes = kEverySurfacePlane;
    ++tiled.SurfaceVersion;
    // The settle frame opens the stores; the next frame queues the wanted pages.
    std::size_t pending = 0;
    for (uint32 frame = 0; frame <= TerrainSurfacePageDriver::kSurfaceSettleFrames + 1u && pending == 0u; ++frame)
    {
        terrain.System.Update(terrain.World, 1.0f / 60.0f);
        pending = terrain.System.SurfacePages().PendingPages(TiledHandleOf(terrain));
    }
    EXPECT_EQ(SceneSurfaceStores(folder.Path(), scene), opened) << "the key changed";
    EXPECT_EQ(pending, WantedBelowPinnedCount(terrain));
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));

    Components::TerrainGrass grass{};
    grass.GroundDarkening = 0.6f;
    terrain.World.AddComponentImmediate<Components::TerrainGrass>(terrain.Entity, grass);
    terrain.World.SwapLifecycleEvents();
    ASSERT_TRUE(SettleSurfacePages(terrain, FramesToSettle(levels.front())));
    const std::vector<SceneSurfaceStore> written = SceneSurfaceStores(folder.Path(), scene);
    ASSERT_EQ(written.size(), 3u);
    EXPECT_TRUE(std::any_of(written.begin(), written.end(), [](const SceneSurfaceStore& store) {
        return store.Plane == PageStreaming::PageFieldKind::Color;
    }));
}

// Add Relief on a flat whole-resident atlas strip terrain replaces the tile set with a noise base and no Full tiles
// yet. The GPU eval-skip path records zero tiles, marks the resident splats baked, and the surface page driver opens
// new stores from the relief heights.
TEST(TerrainRegionBake, AddReliefOnAWholeResidentAtlasTerrainOpensNewSurfaceStores)
{
    ScopedTerrainService scoped;
    auto& service = TerrainService::Get();
    constexpr uint32 kStripTilesX = 9u;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = kTiledTileWorld * static_cast<float32>(kStripTilesX);
    terrain.SizeZ = kTiledTileWorld;
    terrain.HeightScale = kTiledHeightScale;
    terrain.SamplesPerMeter = 1.0f;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;
    const TiledTerrainHandle beforeHandle =
        service.CreateTiledTerrain(service.BuildTiledTerrainConfig(terrain, "strip", std::nullopt));
    terrain.TiledTerrainHandle = beforeHandle.Index;
    terrain.TiledTerrainGeneration = beforeHandle.Generation;
    world.AddComponentImmediate(entity, terrain);
    world.AddComponentImmediate(entity, TerrainTests::TransformOfATerrainWithItsCornerAt(beforeHandle, terrain));
    CreateGlobalRulesModifier(world);
    world.SwapLifecycleEvents();

    TiledTerrainData* beforeTiled = service.GetTiledTerrainData(beforeHandle);
    ASSERT_NE(beforeTiled, nullptr);
    beforeTiled->AtlasGpuBakeEligible = true;
    beforeTiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;

    ScopedStoreFolder folder("strip-add-relief");
    HeightPageStoreLocation cache;
    cache.CacheDirectory = folder.Path();
    service.SetHeightPageStoreLocation(cache);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_TRUE(beforeTiled->PageOverlayCurrent);
    ASSERT_TRUE(beforeTiled->SurfacePages.PinnedLevelsBaked);
    ASSERT_EQ(beforeTiled->SurfacePages.Planes.size(), 2u);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> beforeNormalStore =
        system.SurfacePages().SurfaceStore(beforeHandle, PageStreaming::PageFieldKind::Normal);
    ASSERT_NE(beforeNormalStore, nullptr);
    const PageStreaming::PageAddress topPage{
        0, static_cast<uint8>(beforeNormalStore->Levels().size() - 1u), 0u, 0u};
    const PageStreaming::PageFetchOutcome beforeNormal = beforeNormalStore->Fetch(topPage);
    ASSERT_NE(beforeNormal.Bytes, nullptr);

    ASSERT_TRUE(SpawnGeneratedNoiseVolume(world).IsValid());
    world.SwapLifecycleEvents();
    const std::optional<GeneratedNoiseRelief> relief = ResolveGeneratedNoiseRelief(world);
    ASSERT_TRUE(relief.has_value());
    ASSERT_TRUE(service.CompareTiledTerrainConfig(beforeTiled->Config, terrain, relief).BaseChanged);

    // StepTiledReprovision destroys the flat tile set and creates the noise set with no tiles streamed yet.
    service.DestroyTiledTerrain(beforeHandle);
    const TiledTerrainHandle afterHandle =
        service.CreateTiledTerrain(service.BuildTiledTerrainConfig(terrain, "strip", relief));
    auto* writtenTerrain = world.GetComponentForWrite<Components::Terrain>(entity);
    writtenTerrain->TiledTerrainHandle = afterHandle.Index;
    writtenTerrain->TiledTerrainGeneration = afterHandle.Generation;
    TiledTerrainData* afterTiled = service.GetTiledTerrainData(afterHandle);
    ASSERT_NE(afterTiled, nullptr);
    afterTiled->AtlasGpuBakeEligible = true;
    afterTiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;

    system.Update(world, 1.0f / 60.0f);

    EXPECT_EQ(afterTiled->HeightBakeReport.Path, TerrainHeightBakePath::Gpu);
    EXPECT_TRUE(afterTiled->GpuBakeBatch.Tiles.empty());
    EXPECT_TRUE(afterTiled->ResidentSplatsBaked) << "an empty GPU eval-skip batch leaves resident splats unbaked";
    EXPECT_TRUE(afterTiled->PageOverlayCurrent);
    EXPECT_TRUE(afterTiled->SurfacePages.PinnedLevelsBaked) << "no surface stores opened after Add Relief";
    ASSERT_EQ(afterTiled->SurfacePages.Planes.size(), 2u);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> afterNormalStore =
        system.SurfacePages().SurfaceStore(afterHandle, PageStreaming::PageFieldKind::Normal);
    ASSERT_NE(afterNormalStore, nullptr);
    const PageStreaming::PageFetchOutcome afterNormal = afterNormalStore->Fetch(topPage);
    ASSERT_NE(afterNormal.Bytes, nullptr);
    EXPECT_NE(*afterNormal.Bytes, *beforeNormal.Bytes) << "the surface kept the flat normals from before Add Relief";
}

// Surface pages read the height pages and the modifier overlay, never the resident tile splatmaps, so a terrain whose
// first GPU eval-skip bake is waiting for settle readback opens its surface stores at once.
TEST(TerrainRegionBake, SurfaceStoresOpenBeforeAGpuHeightBakeReadbackBakesResidentSplats)
{
    ScopedTerrainService scoped;
    auto& service = TerrainService::Get();
    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = 3.0f * kTiledTileWorld;
    config.WorldSizeZ = kTiledTileWorld;
    config.HeightScale = kTiledHeightScale;
    config.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = service.CreateTiledTerrain(config);
    TiledTerrainData* tiled = service.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    for (int32 tileX = 0; tileX < 3; ++tileX)
        service.LoadTile(handle, TileCoord{tileX, 0})->LodState = TileLodState::Full;
    tiled->AtlasGpuBakeEligible = true;
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    CreateGlobalRulesModifier(world);
    world.SwapLifecycleEvents();

    ScopedStoreFolder folder("gpu-pending-readback");
    HeightPageStoreLocation cache;
    cache.CacheDirectory = folder.Path();
    service.SetHeightPageStoreLocation(cache);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    ASSERT_FALSE(tiled->GpuBakeBatch.Tiles.empty()) << "the first bake did not take the GPU eval-skip path";
    EXPECT_FALSE(tiled->ResidentSplatsBaked) << "resident splats wait for the GPU settle readback";
    EXPECT_TRUE(tiled->PageOverlayCurrent);
    EXPECT_TRUE(tiled->SurfacePages.PinnedLevelsBaked) << "surface stores waited for resident splats";
    ASSERT_EQ(tiled->SurfacePages.Planes.size(), 2u);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> splatStore =
        system.SurfacePages().SurfaceStore(handle, PageStreaming::PageFieldKind::Splat);
    ASSERT_NE(splatStore, nullptr);
    const PageStreaming::PageAddress topPage{0, static_cast<uint8>(splatStore->Levels().size() - 1u), 0u, 0u};
    const PageStreaming::PageFetchOutcome topSplat = splatStore->Fetch(topPage);
    ASSERT_NE(topSplat.Bytes, nullptr);
    EXPECT_GT(WeightedTexelCount(*topSplat.Bytes), 0u) << "the surface splat page baked all zeros";
}

// The overlay is built only for a terrain that would page (the driver sets its cap), and a terrain
// that starts to page under an unchanged modifier set (its cooked store opened) gets it at the next
// update.
namespace
{
// The layer's delta at level `level` sample (x, z) of face 0: zero where it holds no page.
float32 LayerDelta(const PageStreaming::HeightPageLayer& layer, uint32 level, uint32 x, uint32 z)
{
    const std::span<const float32> page = layer.PageDeltas(PageStreaming::PageAddress{
        0, static_cast<uint8>(level), x / PageStreaming::kPageOwnedSamples, z / PageStreaming::kPageOwnedSamples});
    if (page.empty())
        return 0.0f;
    return page[(z % PageStreaming::kPageOwnedSamples + PageStreaming::kPageApronSamples) * PageStreaming::kPageStrideSamples +
                x % PageStreaming::kPageOwnedSamples + PageStreaming::kPageApronSamples];
}
} // namespace

TEST(TerrainRegionBake, AHeightPageOverlayIsBuiltOnlyOnceTheTerrainWouldPage)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreateFlattenModifier(world, kTiledTileWorld, 300.0f, 20.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(tiled->PageOverlay, nullptr) << "a terrain that keeps its height texture holds no overlay";
    EXPECT_FALSE(tiled->PageOverlayCurrent);

    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(tiled->PageOverlayCurrent);
    EXPECT_NE(tiled->PageOverlay, nullptr) << "the terrain pages now and its modifier reaches it";
}

// A stroke writes the overlay in place: the same object, a new version derived from the one the
// pages hold, and only the edited rect changed, so an edit never copies a large overlay.
TEST(TerrainRegionBake, AnEditInsideTheHeightPageOverlayRebakesItInPlace)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreateFlattenModifier(world, kTiledTileWorld, 500.0f, 20.0f, 300.0f);
    const auto dab = CreateFlattenModifier(world, kTiledTileWorld, 500.0f, 35.0f, 20.0f);
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled->PageOverlay, nullptr);
    const PageStreaming::HeightPageLayer* before = tiled->PageOverlay.get();
    const PageStreaming::PageSampleRect reach = before->Extent(0).value();
    const uint64 version = tiled->PageOverlayVersion;

    world.GetComponentForWrite<Components::TerrainFlattenEffect>(dab)->TargetHeight = 40.0f;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(tiled->PageOverlay.get(), before) << "an edit inside the overlay copied it";
    EXPECT_NE(tiled->PageOverlayVersion, version);
    EXPECT_EQ(tiled->PageOverlayChangedSince, version) << "the pages refresh only the edited rect";
    const PageStreaming::PageSampleRect& changed = tiled->PageOverlayChanged;
    EXPECT_LT(changed.Width(), reach.Width());
    EXPECT_LT(changed.Height(), reach.Height());
    EXPECT_NE(LayerDelta(*tiled->PageOverlay, 0, changed.MinX + changed.Width() / 2u, changed.MinZ + changed.Height() / 2u),
              0.0f);
}

namespace
{
// Two Average flattens in the shared pool, one on the tile seam: the flatten-pool composition the
// overlay must reproduce.
void CreatePooledFlattens(ECS::World& world)
{
    for (const ECS::EntityHandle e : {CreateFlattenModifier(world, kTiledTileWorld, 500.0f, 20.0f, 150.0f),
                                      CreateFlattenModifier(world, kTiledTileWorld + 90.0f, 520.0f, 45.0f, 150.0f)})
        world.GetComponentForWrite<Components::TerrainFlattenEffect>(e)->Blend =
            Components::TerrainModifierBlend::Average;
}

// Every level-0 delta of the overlay, bit for bit, against the composition of the stack minus the
// composition of the base over the overlay's rect.
void ExpectOverlayIsTheComposedDelta(const TiledTerrainData& tiled, const TerrainModifierSystem& system)
{
    ASSERT_NE(tiled.PageOverlay, nullptr);
    ASSERT_TRUE(tiled.PageOverlay->Extent(0).has_value());
    const PageStreaming::PageSampleRect rect = *tiled.PageOverlay->Extent(0);
    std::vector<float32> composed;
    std::vector<float32> base;
    const TerrainModifierSystem baseOnly;
    ASSERT_TRUE(system.ComposeTiledGroundBlock(tiled, kTiledHeightScale, 0.0f, rect.MinX, rect.MinZ, rect.Width(),
                                               rect.Height(), composed));
    ASSERT_TRUE(baseOnly.ComposeTiledGroundBlock(tiled, kTiledHeightScale, 0.0f, rect.MinX, rect.MinZ, rect.Width(),
                                                 rect.Height(), base));
    uint32 mismatches = 0;
    uint32 modified = 0;
    for (uint32 z = 0; z < rect.Height(); ++z)
        for (uint32 x = 0; x < rect.Width(); ++x)
        {
            const std::size_t sample = static_cast<std::size_t>(z) * rect.Width() + x;
            const float32 expected = composed[sample] - base[sample];
            const float32 actual = LayerDelta(*tiled.PageOverlay, 0, rect.MinX + x, rect.MinZ + z);
            mismatches += std::memcmp(&expected, &actual, sizeof(float32)) != 0 ? 1u : 0u;
            modified += expected != 0.0f ? 1u : 0u;
        }
    EXPECT_EQ(mismatches, 0u) << "overlay deltas that differ from the composition";
    EXPECT_GT(modified, 0u) << "the pooled flattens moved no sample";
}
} // namespace

// On a terrain the GPU bake cannot write, the overlay reads the composed height from the baked tiles:
// the modifier stack runs once per edit (in the tile bake), and the overlay still equals the
// composition bit for bit, on the first bake and on an edit.
TEST(TerrainRegionBake, TheHeightPageOverlayReadsTheBakedTilesOfACpuTerrain)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreatePooledFlattens(world);
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_EQ(tiled->HeightBakeReport.Path, TerrainHeightBakePath::Cpu);
    ASSERT_NE(tiled->HeightBakeReport.TerrainRefusal, GpuHeightBakeRefusalReason::None);
    EXPECT_EQ(tiled->HeightBakeReport.PageOverlayComposedSamples, 0u) << "the overlay composed the stack again";
    ExpectOverlayIsTheComposedDelta(*tiled, system);

    const auto dab = CreateFlattenModifier(world, kTiledTileWorld - 40.0f, 480.0f, 35.0f, 20.0f);
    world.GetComponentForWrite<Components::TerrainFlattenEffect>(dab)->Blend = Components::TerrainModifierBlend::Average;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(tiled->HeightBakeReport.PageOverlayComposedSamples, 0u) << "the edit composed the stack again";
    ExpectOverlayIsTheComposedDelta(*tiled, system);
}

// A terrain the GPU bake can write keeps composing the overlay: its CPU tiles wait for the settle
// readback after a GPU bake, so they are not the terrain's heights.
TEST(TerrainRegionBake, TheHeightPageOverlayComposesOnATerrainTheGpuBakeWrites)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    tiled->AtlasGpuBakeEligible = true;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreatePooledFlattens(world);
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(tiled->HeightBakeReport.Path, TerrainHeightBakePath::Cpu);
    EXPECT_EQ(tiled->HeightBakeReport.TerrainRefusal, GpuHeightBakeRefusalReason::None);
    EXPECT_EQ(tiled->HeightBakeReport.ModifierRefusal.Reason, GpuHeightBakeRefusalReason::PooledBlend);
    EXPECT_GT(tiled->HeightBakeReport.PageOverlayComposedSamples, 0u);
    ExpectOverlayIsTheComposedDelta(*tiled, system);
}

namespace
{
// Every sample of every level outside the reach of the reported changed rect holds the same delta in
// `before` and `after`, bit for bit: the pages may skip it.
void ExpectSameDeltasOutsideTheChangedRect(const TiledTerrainData& tiled, const PageStreaming::HeightPageLayer& before,
                                           const PageStreaming::HeightPageLayer& after)
{
    const uint32 samplesX = tiled.Config.TilesPerAxisX * (tiled.Config.TileConfig.HeightmapWidth - 1u) + 1u;
    const uint32 samplesZ = tiled.Config.TilesPerAxisZ * (tiled.Config.TileConfig.HeightmapHeight - 1u) + 1u;
    const std::vector<PageStreaming::PageStoreLevel> levels = PageStreaming::BuildPageStoreLevels(samplesX, samplesZ);
    uint64 mismatched = 0;
    for (uint32 level = 0; level < levels.size(); ++level)
    {
        const PageStreaming::PageSampleRect reach =
            PageStreaming::Level0RectReach(levels, tiled.PageOverlayChanged, level);
        const PageStreaming::PageSampleRect region =
            PageStreaming::Union(PageStreaming::Level0RectReach(levels, before.Extent(0).value(), level),
                                 PageStreaming::Level0RectReach(levels, after.Extent(0).value(), level));
        for (uint32 z = region.MinZ; z <= region.MaxZ; ++z)
            for (uint32 x = region.MinX; x <= region.MaxX; ++x)
            {
                const float32 previous = LayerDelta(before, level, x, z);
                const float32 current = LayerDelta(after, level, x, z);
                if (reach.Contains(x, z) || std::memcmp(&previous, &current, sizeof(float32)) == 0)
                    continue;
                ++mismatched;
                EXPECT_LT(mismatched, 2u) << "level " << level << " sample (" << x << ", " << z << ") " << previous
                                          << " -> " << current << " outside the changed rect";
            }
    }
    EXPECT_EQ(mismatched, 0u);
}
} // namespace

// Dragging a modifier at the edge of the overlay's reach rebuilds the overlay over its new rect but
// composes only the dirty rect and the newly reached strip, keeping every other delta of the previous
// overlay (a marker written into the previous overlay away from the drag survives it), and apart
// from the marker the result equals a full rebuild. It reports only the dirty rect as changed (the
// dragged stamp's old and new bounds), not the grown reach.
TEST(TerrainRegionBake, DraggingAModifierAtTheReachsEdgeComposesOnlyWhatItMoved)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreateFlattenModifier(world, kTiledTileWorld, 500.0f, 20.0f, 300.0f);
    const auto edge = CreateFlattenModifier(world, 1500.0f, 500.0f, 35.0f, 20.0f);
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled->PageOverlay, nullptr);
    // The marker: one level-0 sample at the flatten's centre, far from the dragged stamp.
    const PageStreaming::PageSampleRect before = tiled->PageOverlay->Extent(0).value();
    const uint32 markX = before.MinX + 40u;
    const uint32 markZ = (before.MinZ + before.MaxZ) / 2u;
    constexpr float32 kMarker = 999.0f;
    tiled->PageOverlay->WriteLevel0(0, {markX, markZ, markX, markZ}, std::span<const float32>(&kMarker, 1));
    const auto previous = tiled->PageOverlay;

    world.GetComponentForWrite<Components::WorldTransform>(edge)->Position.X = 1520.0f;
    system.Update(world, 1.0f / 60.0f);
    const auto dragged = tiled->PageOverlay;
    ASSERT_NE(dragged, nullptr);
    const PageStreaming::PageSampleRect reach = dragged->Extent(0).value();
    EXPECT_GT(reach.MaxX, before.MaxX) << "the drag grows the reach";
    EXPECT_EQ(LayerDelta(*dragged, 0, markX, markZ), kMarker) << "a drag at the reach's edge recomposed the whole overlay";
    const PageStreaming::PageSampleRect& changed = tiled->PageOverlayChanged;
    EXPECT_LT(changed.Width(), reach.Width()) << "the drag reported the whole reach";
    EXPECT_LT(changed.Height(), reach.Height()) << "the drag reported the whole reach";
    ExpectSameDeltasOutsideTheChangedRect(*tiled, *previous, *dragged);

    // The same modifiers baked from scratch.
    tiled->PageOverlayCurrent = false;
    TerrainModifierSystem fresh;
    fresh.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled->PageOverlay, nullptr);
    ASSERT_NE(tiled->PageOverlay, dragged);
    for (uint32 level = 0; level < 3; ++level)
        for (uint32 z = reach.MinZ >> level; z <= (reach.MaxZ >> level); z += 3)
            for (uint32 x = reach.MinX >> level; x <= (reach.MaxX >> level); x += 3)
            {
                // The marker and its coarser levels' tent footprint differ by design.
                const bool nearMarker = (x + 2u >= (markX >> level) && x <= (markX >> level) + 2u) &&
                                        (z + 2u >= (markZ >> level) && z <= (markZ >> level) + 2u);
                if (nearMarker)
                    continue;
                ASSERT_NEAR(LayerDelta(*dragged, level, x, z), LayerDelta(*tiled->PageOverlay, level, x, z), 1.0e-6f)
                    << "level " << level << " sample (" << x << ", " << z << ")";
            }
}

// A dab beside the overlay grows it, and the grown overlay reports only the dab's samples as changed
// (the rect the dab alone bakes), not the whole grown area: the pages rewrite the dab, not the stroke.
TEST(TerrainRegionBake, ADabThatGrowsTheHeightPageOverlayReportsOnlyTheDabsSamples)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    const auto aloneHandle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    auto* alone = svc.GetTiledTerrainData(aloneHandle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_NE(alone, nullptr);
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreateFlattenModifier(world, kTiledTileWorld, 500.0f, 35.0f, 20.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled->PageOverlay, nullptr);
    const PageStreaming::PageSampleRect first = tiled->PageOverlay->Extent(0).value();
    const uint64 version = tiled->PageOverlayVersion;

    CreateFlattenModifier(world, kTiledTileWorld + 40.0f, 500.0f, 35.0f, 20.0f);
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled->PageOverlay, nullptr);
    const PageStreaming::PageSampleRect grown = tiled->PageOverlay->Extent(0).value();
    ASSERT_GT(grown.MaxX, first.MaxX) << "the second dab grows the overlay";
    EXPECT_EQ(tiled->PageOverlayChangedSince, version);

    // The second dab alone, on a terrain of its own.
    ECS::World aloneWorld;
    RegisterModifierLifecycleEvents(aloneWorld);
    CreateTiledTerrainEntity(aloneWorld, aloneHandle, 2);
    CreateFlattenModifier(aloneWorld, kTiledTileWorld + 40.0f, 500.0f, 35.0f, 20.0f);
    alone->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    TerrainModifierSystem aloneSystem;
    aloneSystem.Update(aloneWorld, 1.0f / 60.0f);
    ASSERT_NE(alone->PageOverlay, nullptr);
    const PageStreaming::PageSampleRect dab = alone->PageOverlay->Extent(0).value();

    const PageStreaming::PageSampleRect& changed = tiled->PageOverlayChanged;
    EXPECT_EQ(changed.MinX, dab.MinX);
    EXPECT_EQ(changed.MinZ, dab.MinZ);
    EXPECT_EQ(changed.MaxX, dab.MaxX);
    EXPECT_EQ(changed.MaxZ, dab.MaxZ);
    EXPECT_LT(changed.Width(), grown.Width()) << "the grown overlay reported its whole area";
}

// Deleting a modifier at the overlay's edge reports a rect that covers the deleted modifier's old
// bounds, and its samples return to the base.
TEST(TerrainRegionBake, DeletingAModifierAtTheHeightPageOverlaysEdgeReportsItsOldBounds)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreateFlattenModifier(world, kTiledTileWorld, 500.0f, 35.0f, 20.0f);
    const auto edge = CreateFlattenModifier(world, kTiledTileWorld + 40.0f, 500.0f, 35.0f, 20.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled->PageOverlay, nullptr);
    const PageStreaming::PageSampleRect old = tiled->PageOverlay->Extent(0).value();
    // Each stamp (20 m radius) spans 59 level-0 samples: the first one starts at the overlay's MinX,
    // the edge one ends at its MaxX.
    constexpr uint32 kEdgeStampSamples = 59u;
    const uint32 centerX = old.MaxX - 20u;
    const uint32 centerZ = (old.MinZ + old.MaxZ) / 2u;
    EXPECT_NE(LayerDelta(*tiled->PageOverlay, 0, centerX, centerZ), 0.0f);

    world.DestroyEntityImmediate(edge);
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled->PageOverlay, nullptr);
    const PageStreaming::PageSampleRect& changed = tiled->PageOverlayChanged;
    EXPECT_GE(changed.MaxX, old.MaxX) << "the reported rect misses the deleted modifier's old bounds";
    EXPECT_LE(changed.MinX, old.MaxX - (kEdgeStampSamples - 1u));
    EXPECT_LE(changed.MinZ, centerZ);
    EXPECT_GE(changed.MaxZ, centerZ);
    for (uint32 x = old.MinX + kEdgeStampSamples; x <= old.MaxX; ++x)
        EXPECT_EQ(LayerDelta(*tiled->PageOverlay, 0, x, centerZ), 0.0f) << "sample " << x << " kept the deleted delta";
}

// Deleting the last height modifier releases the overlay and reports its whole area as changed: the
// pages return to the base under all of it.
TEST(TerrainRegionBake, DeletingTheLastHeightModifierReportsTheReleasedOverlaysWholeArea)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    const auto only = CreateFlattenModifier(world, kTiledTileWorld, 500.0f, 35.0f, 20.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled->PageOverlay, nullptr);
    const PageStreaming::PageSampleRect old = tiled->PageOverlay->Extent(0).value();
    const uint64 version = tiled->PageOverlayVersion;

    world.DestroyEntityImmediate(only);
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(tiled->PageOverlay, nullptr);
    EXPECT_EQ(tiled->PageOverlayChangedSince, version);
    const PageStreaming::PageSampleRect& changed = tiled->PageOverlayChanged;
    EXPECT_EQ(changed.MinX, old.MinX);
    EXPECT_EQ(changed.MinZ, old.MinZ);
    EXPECT_EQ(changed.MaxX, old.MaxX);
    EXPECT_EQ(changed.MaxZ, old.MaxZ);
}

// An overlay rebuilt from scratch (its modifiers' data is no longer current) reports its whole area
// as changed: the pages hold no overlay it derives from.
TEST(TerrainRegionBake, AHeightPageOverlayRebuiltFromScratchReportsItsWholeArea)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreateFlattenModifier(world, kTiledTileWorld, 500.0f, 35.0f, 20.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled->PageOverlay, nullptr);
    const PageStreaming::PageSampleRect first = tiled->PageOverlay->Extent(0).value();

    CreateFlattenModifier(world, kTiledTileWorld + 40.0f, 500.0f, 35.0f, 20.0f);
    tiled->PageOverlayCurrent = false;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled->PageOverlay, nullptr);
    const PageStreaming::PageSampleRect grown = tiled->PageOverlay->Extent(0).value();
    const PageStreaming::PageSampleRect& changed = tiled->PageOverlayChanged;
    EXPECT_EQ(changed.MinX, std::min(first.MinX, grown.MinX));
    EXPECT_EQ(changed.MinZ, std::min(first.MinZ, grown.MinZ));
    EXPECT_EQ(changed.MaxX, std::max(first.MaxX, grown.MaxX));
    EXPECT_EQ(changed.MaxZ, std::max(first.MaxZ, grown.MaxZ));
}

// Two terrains' data never publish the same overlay version: a scene load rebuilds a terrain's data
// while its pages stay resident, and the pages tell the rebuilt data's overlay from the one they
// hold by its version (TerrainPages rewrites every page either overlay reaches).
TEST(TerrainRegionBake, NoTwoTerrainsDataPublishTheSameHeightPageOverlayVersion)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto first = CreateResidentTiledTerrain(svc, 2);
    const auto second = CreateResidentTiledTerrain(svc, 2);
    auto* firstTiled = svc.GetTiledTerrainData(first);
    auto* secondTiled = svc.GetTiledTerrainData(second);
    ASSERT_NE(firstTiled, nullptr);
    ASSERT_NE(secondTiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, first, 2);
    CreateTiledTerrainEntity(world, second, 2);
    CreateFlattenModifier(world, kTiledTileWorld, 300.0f, 20.0f);
    firstTiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    secondTiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(firstTiled->PageOverlay, nullptr);
    ASSERT_NE(secondTiled->PageOverlay, nullptr);
    EXPECT_NE(firstTiled->PageOverlayVersion, secondTiled->PageOverlayVersion);
    EXPECT_EQ(secondTiled->PageOverlayChangedSince, 0u) << "its first overlay changes the unmodified base";
    EXPECT_NE(secondTiled->PageOverlayChangedSince, firstTiled->PageOverlayVersion);
}

// A terrain whose cooked store is off its tile lattice (PageOverlayOffGrid) builds no overlay once a
// height modifier reaches it: it keeps its texture, is refused (the driver logs OverlayGridRefusal)
// and stops waiting, so the modifier system does not rebake it every frame. With no modifier
// reaching it, it pages.
TEST(TerrainRegionBake, AHeightPageOverlayOffTheStoresGridIsRefused)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    tiled->PageOverlayOffGrid = true;
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(tiled->PageOverlayCurrent) << "no modifier reaches it: it pages on its own grid";
    EXPECT_FALSE(tiled->PageOverlayRefusedOffGrid);

    CreateFlattenModifier(world, kTiledTileWorld, 300.0f, 20.0f);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(tiled->PageOverlay, nullptr);
    EXPECT_FALSE(tiled->PageOverlayCurrent) << "a modifier reaches it: it keeps its height texture";
    EXPECT_TRUE(tiled->PageOverlayRefusedOffGrid);
    EXPECT_FALSE(tiled->AwaitsPageOverlay()) << "a refused terrain is not rebaked every frame";
}

// A modifier whose overlay is over the cap: nothing is built, the terrain keeps its texture
// (PageOverlayCurrent stays false, so TerrainHeightIsPaged says no) and the refused bytes are
// what the driver's OverlayRefusal names.
TEST(TerrainRegionBake, AHeightPageOverlayOverTheCapIsRefused)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreateFlattenModifier(world, 0.0f, 0.0f, 20.0f, 4.0f * kTiledTileWorld);
    const uint32 samplesX = tiled->Config.TilesPerAxisX * (tiled->Config.TileConfig.HeightmapWidth - 1u) + 1u;
    const uint32 samplesZ = tiled->Config.TilesPerAxisZ * (tiled->Config.TileConfig.HeightmapHeight - 1u) + 1u;
    const PageStreaming::PageSampleRect whole{0, 0, samplesX - 1u, samplesZ - 1u};
    const uint64 wholeTerrain =
        PageStreaming::HeightPageLayerBytesOver(PageStreaming::BuildPageStoreLevels(samplesX, samplesZ), std::span(&whole, 1));
    tiled->PageOverlayByteCap = wholeTerrain - 1u;
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(tiled->PageOverlay, nullptr);
    EXPECT_FALSE(tiled->PageOverlayCurrent) << "a refused terrain must not page without its modifiers";
    EXPECT_EQ(tiled->PageOverlayRefusedBytes, wholeTerrain) << "the modifier reaches every sample";
}

// Two small modifiers at opposite corners: the dense rect that unites their bounds would pass the cap,
// the pages under each fit it, so the terrain pages with both.
TEST(TerrainRegionBake, TwoModifiersAtOppositeCornersPageUnderACapTheirUnitedRectWouldPass)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreateFlattenModifier(world, 60.0f, 60.0f, 20.0f, 20.0f);
    CreateFlattenModifier(world, 2.0f * kTiledTileWorld - 60.0f, 2.0f * kTiledTileWorld - 60.0f, 20.0f, 20.0f);
    const uint32 samplesX = tiled->Config.TilesPerAxisX * (tiled->Config.TileConfig.HeightmapWidth - 1u) + 1u;
    const uint32 samplesZ = tiled->Config.TilesPerAxisZ * (tiled->Config.TileConfig.HeightmapHeight - 1u) + 1u;
    const std::vector<PageStreaming::PageStoreLevel> levels = PageStreaming::BuildPageStoreLevels(samplesX, samplesZ);
    // The dense rect's bytes: every sample of the united bounds at every level, 4 B each.
    uint64 united = 0;
    for (uint32 level = 0; level < levels.size(); ++level)
    {
        const PageStreaming::PageSampleRect reach =
            PageStreaming::Level0RectReach(levels, PageStreaming::PageSampleRect{30, 30, samplesX - 31u, samplesZ - 31u}, level);
        united += uint64{reach.Width()} * reach.Height() * sizeof(float32);
    }
    tiled->PageOverlayByteCap = 8ull << 20;
    ASSERT_GT(united, tiled->PageOverlayByteCap) << "the united rect would be refused";
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled->PageOverlay, nullptr) << "refused: " << tiled->PageOverlayRefusedBytes << " bytes";
    EXPECT_TRUE(tiled->PageOverlayCurrent);
    EXPECT_EQ(tiled->PageOverlayRefusedBytes, 0u);
    EXPECT_LE(tiled->PageOverlay->Bytes(), tiled->PageOverlayByteCap);
}

// ============================================================================
// A tiled terrain starts from its Terrain.baseSource (#2389)
// ============================================================================

namespace
{
// A 2 x 1 tiled terrain (1024 m tiles of 1025^2 at 1 sample/m) whose corner is off the
// world origin, so a base fill that ignored the corner would sample the wrong place.
constexpr float32 kBaseTerrainOriginX = -1024.0f;
constexpr float32 kBaseTerrainOriginZ = -512.0f;

TiledTerrainConfig MakeBaseTestTiledConfig(TiledTerrainBase base)
{
    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 2.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    cfg.Base = std::move(base);
    return cfg;
}

// The oracle: the base FillHeightfieldBaseRegion gives an UNTILED terrain of the same
// footprint at 1 sample/m (2049 x 1025), the ground the issue expects a tiled terrain
// to show. Its sample (i, j) sits i, j metres from the corner.
Terrain::HeightfieldData MakeUntiledBaseOracle(const TiledTerrainConfig& cfg)
{
    const uint32 w = static_cast<uint32>(cfg.WorldSizeX) + 1;
    const uint32 h = static_cast<uint32>(cfg.WorldSizeZ) + 1;
    Terrain::HeightfieldData oracle(w, h);
    FillHeightfieldBaseRegion(oracle, cfg.Base.Source, cfg.Base.Heightmap.get(), 0, 0,
                              static_cast<int32>(w) - 1, static_cast<int32>(h) - 1);
    return oracle;
}

// Compare every `stride`-th sample of a tile's heightfield (coarse or full) with the
// untiled oracle at the same metre, plus the tile's last row and column (the seam a
// neighbour shares). The tile's samples sit on whole metres of the oracle's lattice
// (1 m at full detail, 8 m coarse). A sample past the footprint (a tile grid that
// overhangs it) is compared with the oracle's nearest edge sample: the heightmap's edge.
// Returns the number of samples compared.
uint32 ExpectTileMatchesUntiledBase(const TerrainTileData& tile, const TiledTerrainData& tiled,
                                    const Terrain::HeightfieldData& oracle, uint32 stride,
                                    const char* label)
{
    const uint32 w = tile.Heightfield().GetWidth();
    const uint32 h = tile.Heightfield().GetHeight();
    const uint32 metresPerSampleX = static_cast<uint32>(tiled.Config.TileWorldSize) / (w - 1);
    const uint32 metresPerSampleZ = static_cast<uint32>(tiled.Config.TileWorldSize) / (h - 1);
    const uint32 tileMetreX = static_cast<uint32>(tile.Coord.X) * static_cast<uint32>(tiled.Config.TileWorldSize);
    const uint32 tileMetreZ = static_cast<uint32>(tile.Coord.Z) * static_cast<uint32>(tiled.Config.TileWorldSize);
    uint32 compared = 0;
    for (uint32 z = 0; z < h; ++z)
    {
        if (z % stride != 0 && z != h - 1)
            continue;
        for (uint32 x = 0; x < w; ++x)
        {
            if (x % stride != 0 && x != w - 1)
                continue;
            const float32 expected =
                oracle.GetSample(std::min(tileMetreX + x * metresPerSampleX, oracle.GetWidth() - 1),
                                 std::min(tileMetreZ + z * metresPerSampleZ, oracle.GetHeight() - 1));
            EXPECT_NEAR(tile.Heightfield().GetSample(x, z), expected, 1.0e-5f)
                << label << ": tile (" << tile.Coord.X << "," << tile.Coord.Z << ") sample (" << x
                << "," << z << ") is not the untiled base at that position";
            ++compared;
        }
    }
    return compared;
}

// A 33 x 33 decoded heightmap with relief in both axes (the same source the untiled
// heightmap-base tests use), seeded into the service's decode cache.
std::shared_ptr<const Terrain::HeightfieldData> SeedNoiseHeightmap(TerrainService& svc,
                                                                    const GUID& guid)
{
    Terrain::HeightfieldData source(33, 33);
    source.FillWithNoise(3.0f, 1.0f, 4, 99);
    svc.SeedDecodedHeightmapForTests(guid, source);
    return svc.ResolveHeightmapAsset(guid);
}
} // namespace

// THE ISSUE (#2389): past 1025 samples a side a terrain tiles, and every tile used to
// start from the procedural tile noise whatever Terrain.baseSource said. Each authored
// base is checked through both production producers of a resident tile — the load fill
// and the modifier bake (BakeTiledFull -> ComposeTileHeights) — against what an untiled
// terrain of the same footprint starts from. Missing heightmap: flat, as untiled.
//
// The flatten sits inside tile (1,0) only; the oracle comparison runs over tile (0,0),
// which it never reaches, and over the seam column tile (1,0) shares with it. The
// positive control proves the bake ran (the flatten is in tile (1,0)).
TEST(TerrainRegionBake, TiledTerrainStartsFromItsAuthoredBase)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);

    struct BaseCase
    {
        const char* Label;
        TiledTerrainBase Base;
    };
    const BaseCase cases[] = {
        {"heightmap",
         svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, heightmapGuid)},
        {"missing heightmap",
         svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, GUID::Null())},
        {"flat", svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::Flat, heightmapGuid)},
    };

    for (const BaseCase& baseCase : cases)
    {
        const TiledTerrainConfig cfg = MakeBaseTestTiledConfig(baseCase.Base);
        const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
        auto* tiled = svc.GetTiledTerrainData(handle);
        ASSERT_NE(tiled, nullptr);
        TerrainTests::PlaceTiledTerrainCorner(*tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);
        for (int32 x = 0; x < 2; ++x)
            svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

        const Terrain::HeightfieldData oracle = MakeUntiledBaseOracle(cfg);
        std::string label = std::string(baseCase.Label) + ", loaded";
        EXPECT_GT(ExpectTileMatchesUntiledBase(*Tile(tiled, 0, 0), *tiled, oracle, 37, label.c_str()),
                  700u);
        ExpectTileMatchesUntiledBase(*Tile(tiled, 1, 0), *tiled, oracle, 37, label.c_str());

        // The modifier bake re-fills every Full tile from the base before the stack.
        ECS::World world;
        RegisterModifierLifecycleEvents(world);
        const auto terrainEntity = CreateTiledTerrainEntity(world, handle, 2);
        auto* terrain = world.GetComponentForWrite<Components::Terrain>(terrainEntity);
        terrain->BaseSource = baseCase.Base.Source;
        terrain->TerrainAssetGuid.Set(heightmapGuid);
        // The entity's transform is the terrain's center. The modifier system writes the set's corner
        // from it, so the corner stays equal to the corner that PlaceTiledTerrainCorner set above.
        auto* terrainXf = world.GetComponentForWrite<Components::WorldTransform>(terrainEntity);
        terrainXf->Position.X = kBaseTerrainOriginX + kTiledTileWorld;
        terrainXf->Position.Z = kBaseTerrainOriginZ + 0.5f * kTiledTileWorld;
        const float32 flattenX = kBaseTerrainOriginX + 1.5f * kTiledTileWorld;
        const float32 flattenZ = kBaseTerrainOriginZ + 0.5f * kTiledTileWorld;
        CreateFlattenModifier(world, flattenX, flattenZ, 20.0f);
        TerrainModifierSystem system;
        system.Update(world, 1.0f / 60.0f);

        label = std::string(baseCase.Label) + ", baked";
        ExpectTileMatchesUntiledBase(*Tile(tiled, 0, 0), *tiled, oracle, 37, label.c_str());
        const TerrainTileData& tile10 = *Tile(tiled, 1, 0);
        for (uint32 z = 0; z < tile10.Heightfield().GetHeight(); z += 37)
            EXPECT_NEAR(tile10.Heightfield().GetSample(0, z),
                        Tile(tiled, 0, 0)->Heightfield().GetSample(static_cast<uint32>(kTiledTileWorld), z),
                        1.0e-6f)
                << label << ": tiles (0,0) and (1,0) disagree on their shared edge at z " << z;

        // Positive control: the bake ran and applied the flatten inside tile (1,0).
        const float32 flattened =
            tile10.Heightfield().GetSample(static_cast<uint32>(0.5f * kTiledTileWorld),
                                         static_cast<uint32>(0.5f * kTiledTileWorld));
        EXPECT_NEAR(flattened, 20.0f / kTiledHeightScale, 1.0e-4f) << label;

        svc.DestroyTiledTerrain(handle);
    }
}

// The streamed producer: TileStreamingManager's coarse and full jobs fill each tile on a
// worker, and a tile no modifier reaches keeps that fill as its final ground (no bake ever
// re-fills it), so a modifier-free tiled terrain shows exactly what the jobs wrote. Both
// stages are compared: a tile is Coarse for at least one Update between its coarse
// integration and its full one, which integrates on a later Update.
TEST(TerrainRegionBake, StreamedTilesStartFromTheHeightmapBase)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);

    const TiledTerrainConfig cfg = MakeBaseTestTiledConfig(
        svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, heightmapGuid));
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    TerrainTests::PlaceTiledTerrainCorner(*tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);
    const Terrain::HeightfieldData oracle = MakeUntiledBaseOracle(cfg);

    JobSystem::WorkStealingThreadPool pool(4);
    TileStreamingManager streaming(&pool);
    const std::vector<Mathematics::WorldPosition> cameras{
        {kBaseTerrainOriginX + kTiledTileWorld, 50.0f, kBaseTerrainOriginZ + 0.5f * kTiledTileWorld}};

    std::array<bool, 2> sawCoarse{};
    std::array<bool, 2> sawFull{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!(sawFull[0] && sawFull[1]) && std::chrono::steady_clock::now() < deadline)
    {
        streaming.Update(handle, *tiled, svc, cameras, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                         4.0f * kTiledTileWorld, 1.0f / 60.0f, UneditedTerrainValues(*tiled), false, false);
        for (int32 x = 0; x < 2; ++x)
        {
            const auto it = tiled->Tiles.find(TileCoord{x, 0});
            if (it == tiled->Tiles.end() || !it->second)
                continue;
            const TerrainTileData& tile = *it->second;
            if (tile.LodState == TileLodState::Coarse && !sawCoarse[x])
            {
                sawCoarse[x] = true;
                ExpectTileMatchesUntiledBase(tile, *tiled, oracle, 1, "coarse job");
            }
            if (tile.LodState == TileLodState::Full && !sawFull[x])
            {
                sawFull[x] = true;
                ExpectTileMatchesUntiledBase(tile, *tiled, oracle, 37, "full job");
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_TRUE(sawCoarse[0] && sawCoarse[1]) << "a tile skipped its coarse stage";
    ASSERT_TRUE(sawFull[0] && sawFull[1]) << "the tiles did not stream in within the deadline";
}

namespace
{
// Every sample of a streamed tile, bit for bit, against the base fill of that tile in the terrain's bake frame: the
// frame's corner, and the noise at the frame's anchor plus the frame position.
void ExpectTileIsTheBaseFillInItsFrame(const TerrainTileData& tile, const TiledTerrainData& tiled, const char* label)
{
    const uint32 w = tile.Heightfield().GetWidth();
    const uint32 h = tile.Heightfield().GetHeight();
    const TerrainBakeFrame& frame = tiled.BakeFrame();
    const float32 tileWorld = tiled.Config.TileWorldSize;
    Terrain::HeightfieldData oracle(w, h, 0.0f);
    FillTiledBaseRegion(oracle, tiled.Config, frame.CornerX(), frame.CornerZ(), frame.AnchorX(), frame.AnchorZ(),
                        TileWorldOrigin(frame.CornerX(), tile.Coord.X, tileWorld),
                        TileWorldOrigin(frame.CornerZ(), tile.Coord.Z, tileWorld), tileWorld, tileWorld, 0, 0,
                        static_cast<int32>(w) - 1, static_cast<int32>(h) - 1, 0.0f);
    for (uint32 z = 0; z < h; ++z)
        for (uint32 x = 0; x < w; ++x)
            ASSERT_EQ(std::bit_cast<uint32>(tile.Heightfield().GetSample(x, z)), std::bit_cast<uint32>(oracle.GetSample(x, z)))
                << label << ": tile (" << tile.Coord.X << "," << tile.Coord.Z << ") sample (" << x << "," << z << ")";
}
} // namespace

// A tiled terrain 300 km out with the noise base: the coarse and the full streaming job fill each tile in the
// terrain's bake frame, with the noise read at the frame's anchor plus the frame position.
TEST(TerrainRegionBake, StreamedTilesOfAFarTerrainStartFromTheNoiseBaseAtTheFramesAnchor)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(MakeBaseTestTiledConfig(TerrainTests::GeneratedNoiseBase()));
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    constexpr float64 kFarMeters = 292.0 * Mathematics::kWorldSectorSize;
    const float64 cornerX = kFarMeters - kTiledTileWorld + 13.37;
    const float64 cornerZ = kFarMeters - 0.5 * kTiledTileWorld - 7.7;
    TerrainTests::PlaceTiledTerrainCorner(*tiled, cornerX, cornerZ);
    ASSERT_EQ(tiled->BakeFrame().AnchorX(), static_cast<float32>(kFarMeters));

    JobSystem::WorkStealingThreadPool pool(4);
    TileStreamingManager streaming(&pool);
    const std::vector<Mathematics::WorldPosition> cameras{
        {cornerX + kTiledTileWorld, 50.0, cornerZ + 0.5 * kTiledTileWorld}};
    std::array<bool, 2> sawCoarse{};
    std::array<bool, 2> sawFull{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!(sawFull[0] && sawFull[1]) && std::chrono::steady_clock::now() < deadline)
    {
        streaming.Update(handle, *tiled, svc, cameras, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                         4.0f * kTiledTileWorld, 1.0f / 60.0f, UneditedTerrainValues(*tiled), false, false);
        for (int32 x = 0; x < 2; ++x)
        {
            const auto it = tiled->Tiles.find(TileCoord{x, 0});
            if (it == tiled->Tiles.end() || !it->second)
                continue;
            const TerrainTileData& tile = *it->second;
            if (tile.LodState == TileLodState::Coarse && !sawCoarse[x])
            {
                sawCoarse[x] = true;
                ExpectTileIsTheBaseFillInItsFrame(tile, *tiled, "coarse job");
            }
            if (tile.LodState == TileLodState::Full && !sawFull[x])
            {
                sawFull[x] = true;
                ExpectTileIsTheBaseFillInItsFrame(tile, *tiled, "full job");
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_TRUE(sawCoarse[0] && sawCoarse[1]) << "a tile skipped its coarse stage";
    ASSERT_TRUE(sawFull[0] && sawFull[1]) << "the tiles did not stream in within the deadline";
}

// A 16 km strip whose pages publish GPU tables streams the tiles within its Streaming Radius, past a far clip
// beyond its far corner. One drawn from its textures keeps the configured 3000 m Far Clip, so it streams the
// tiles within that clip plus one tile, not the strip's whole area. Unrequested pages publish no table.
TEST(TerrainRegionBake, APagedTerrainStreamsNoTilePastItsStreamingRadius)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 16000.0f;
    cfg.WorldSizeZ = 1000.0f;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    cfg.StreamingRadius = 2500.0f;
    cfg.Base = svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::Flat, GUID{});
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    TiledTerrainData* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_EQ(tiled->Config.TilesPerAxisX, 16u);
    EXPECT_FALSE(TerrainPublishesGpuPages(svc.GetTerrainPages(), {tiled->GlobalGpuHandleIndex, tiled->GlobalGpuHandleGeneration}));

    struct Arm
    {
        bool PublishesGpuPages;
        float32 FarClip;   // the Scene View's far clip for such a terrain
        uint32 Tiles;      // tile centers 0, 1, 2 ... tiles from the camera inside the radius
        const char* Label;
    };
    // The camera is over the middle of the first 1000 m tile. Paged: within 2500 m, 3 tiles. Textures: within
    // 3000 + 1000 m, 5 tiles of 16.
    const Arm arms[] = {{true, 20000.0f, 3u, "paged, far clip past the far corner"},
                        {false, 3000.0f, 5u, "drawn from its textures, configured far clip"}};
    const std::vector<Mathematics::WorldPosition> cameras{{500.0, 50.0, 500.0}};
    for (const Arm& arm : arms)
    {
        TerrainRenderedViews views;
        views.MaxFarClip = arm.FarClip;
        JobSystem::WorkStealingThreadPool pool(2);
        TileStreamingManager streaming(&pool);
        streaming.Update(handle, *tiled, svc, cameras, Mathematics::Vector3{1.0f, 0.0f, 0.0f},
                         views.TileStreamingRadius(tiled->Config.StreamingRadius, tiled->Config.TileWorldSize,
                                                   arm.PublishesGpuPages),
                         1.0f / 60.0f, UneditedTerrainValues(*tiled), false, false);
        const TileStreamingManager::Stats stats = streaming.GetStats();
        EXPECT_EQ(stats.TilesActive + stats.TilesLoading + stats.TilesPending, arm.Tiles) << arm.Label;
        streaming.Forget(handle.Index);
    }
}

// #6332: a one-map terrain baked to 0 to 1200 m at Height Scale 1 reports those meters, not the
// [0, Height Scale] band it reports before its first bake.
TEST(TerrainHeightRange, AOneMapTerrainReportsItsBakedHeightsInMeters)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    Terrain::TerrainConfig cfg{};
    cfg.HeightmapWidth = 65;
    cfg.HeightmapHeight = 65;
    cfg.WorldSizeX = 64.0f;
    cfg.WorldSizeZ = 64.0f;
    cfg.HeightScale = 1.0f;
    cfg.LODLevels = 4;
    const TerrainHandle handle = svc.CreateTerrain(cfg);
    TerrainData* data = svc.GetTerrainData(handle);
    ASSERT_NE(data, nullptr);

    Components::Terrain terrain{};
    terrain.HeightScale = 1.0f;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;
    const TerrainHeightRangeMeters before = svc.GetHeightRangeMeters(terrain, std::nullopt);
    EXPECT_FLOAT_EQ(before.Min, 0.0f);
    EXPECT_FLOAT_EQ(before.Max, 1.0f) << "before its first bake a terrain reports the Height Scale band";

    for (uint32 z = 0; z < 65; ++z)
        for (uint32 x = 0; x < 65; ++x)
            data->Heightfield.SetSample(x, z, 1200.0f * static_cast<float32>(x) / 64.0f);
    data->ResetSplatmapAndCommitRange();

    const TerrainHeightRangeMeters after = svc.GetHeightRangeMeters(terrain, std::nullopt);
    EXPECT_FLOAT_EQ(after.Min, 0.0f);
    EXPECT_FLOAT_EQ(after.Max, 1200.0f) << "the range does not widen to the baked heights";
}

// A Coarse tile arrives with its full-resolution stand-in (the upsampled heights and their normal)
// built on the streaming worker, current for the heightfield it integrated with, so the frame that
// patches it copies texels: computing it there costs about 16 ms per tile on the frame thread
// (#3409). The stand-in is byte-equal to one built from the integrated heightfield.
TEST(TerrainRegionBake, ACoarseArrivalCarriesItsStandInFromTheStreamingJob)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);
    const TiledTerrainConfig cfg = MakeBaseTestTiledConfig(
        svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, heightmapGuid));
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    TerrainTests::PlaceTiledTerrainCorner(*tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);

    JobSystem::WorkStealingThreadPool pool(4);
    TileStreamingManager streaming(&pool);
    const std::vector<Mathematics::WorldPosition> cameras{
        {kBaseTerrainOriginX + kTiledTileWorld, 50.0f, kBaseTerrainOriginZ + 0.5f * kTiledTileWorld}};
    const uint32 tileRes = tiled->Config.TileConfig.HeightmapWidth;
    const float32 tileWorld = tiled->Config.TileWorldSize;
    const float32 heightScale = tiled->Config.HeightScale;

    const TerrainTileData* coarseTile = nullptr;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!coarseTile && std::chrono::steady_clock::now() < deadline)
    {
        streaming.Update(handle, *tiled, svc, cameras, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                         4.0f * kTiledTileWorld, 1.0f / 60.0f, UneditedTerrainValues(*tiled), false, false);
        for (const auto& [coord, tile] : tiled->Tiles)
            if (tile && tile->LodState == TileLodState::Coarse)
                coarseTile = tile.get();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_NE(coarseTile, nullptr) << "no tile reached its coarse stage within the deadline";
    ASSERT_NE(coarseTile->CoarseStandIn, nullptr) << "the coarse job built no stand-in";
    const CoarseTileStandIn& standIn = *coarseTile->CoarseStandIn;
    EXPECT_TRUE(standIn.Matches(tileRes, tileWorld, heightScale, coarseTile->HeightfieldVersion))
        << "the extraction would rebuild the stand-in on the frame thread";

    CoarseTileStandIn rebuilt;
    BuildCoarseTileStandIn(coarseTile->Heightfield(), tileRes, tileWorld, heightScale, rebuilt);
    ASSERT_EQ(standIn.Heights.GetSampleCount(), rebuilt.Heights.GetSampleCount());
    EXPECT_EQ(0, std::memcmp(standIn.Heights.GetRawSamples(), rebuilt.Heights.GetRawSamples(),
                             rebuilt.Heights.GetSampleCount() * sizeof(float32)));
    EXPECT_EQ(standIn.Normalmap, rebuilt.Normalmap);
}

namespace
{
// One tiled terrain streamed by a manager shared with another, and the ground it must show.
struct StreamedTiledTerrain
{
    const char* Label = nullptr;
    TiledTerrainHandle Handle;
    TiledTerrainData* Tiled = nullptr;
    Terrain::HeightfieldData Oracle;
};

// A 2 x 1 tiled terrain at the base-test corner whose ground is `source`.
StreamedTiledTerrain ProvisionStreamedTerrain(TerrainService& svc, const char* label,
                                              Components::TerrainBaseSource source,
                                              const GUID& heightmapGuid)
{
    const TiledTerrainConfig cfg = MakeBaseTestTiledConfig(svc.ResolveTiledTerrainBase(source, heightmapGuid));
    StreamedTiledTerrain terrain;
    terrain.Label = label;
    terrain.Handle = svc.CreateTiledTerrain(cfg);
    terrain.Tiled = svc.GetTiledTerrainData(terrain.Handle);
    if (terrain.Tiled)
    {
        TerrainTests::PlaceTiledTerrainCorner(*terrain.Tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);
    }
    terrain.Oracle = MakeUntiledBaseOracle(cfg);
    return terrain;
}

bool AllTilesCoarse(const TiledTerrainData& tiled)
{
    const size_t tileCount = static_cast<size_t>(tiled.Config.TilesPerAxisX) * tiled.Config.TilesPerAxisZ;
    return tiled.Tiles.size() == tileCount && std::ranges::all_of(tiled.Tiles, [](const auto& entry) {
               return entry.second && entry.second->LodState == TileLodState::Coarse;
           });
}

bool AllTilesFull(const TiledTerrainData& tiled)
{
    for (uint32 z = 0; z < tiled.Config.TilesPerAxisZ; ++z)
    {
        for (uint32 x = 0; x < tiled.Config.TilesPerAxisX; ++x)
        {
            const auto it = tiled.Tiles.find(TileCoord{static_cast<int32>(x), static_cast<int32>(z)});
            if (it == tiled.Tiles.end() || !it->second || it->second->LodState != TileLodState::Full)
                return false;
        }
    }
    return true;
}

bool AllTerrainsFull(std::span<const StreamedTiledTerrain> terrains)
{
    for (const StreamedTiledTerrain& terrain : terrains)
    {
        if (!AllTilesFull(*terrain.Tiled))
            return false;
    }
    return true;
}

bool AnyTileCoarse(const TiledTerrainData& tiled)
{
    for (const auto& [coord, tile] : tiled.Tiles)
    {
        if (tile && tile->LodState == TileLodState::Coarse)
            return true;
    }
    return false;
}

// One frame of the extraction system's call pattern: one Update per terrain on the shared
// manager, then every resident tile of that terrain is compared with its own ground.
void StreamOneFrame(TileStreamingManager& streaming, TerrainService& svc,
                    std::span<const StreamedTiledTerrain> terrains)
{
    const std::vector<Mathematics::WorldPosition> cameras{
        {kBaseTerrainOriginX + kTiledTileWorld, 50.0f, kBaseTerrainOriginZ + 0.5f * kTiledTileWorld}};
    for (const StreamedTiledTerrain& terrain : terrains)
    {
        streaming.Update(terrain.Handle, *terrain.Tiled, svc, cameras,
                         Mathematics::Vector3{0.0f, 0.0f, 1.0f}, 4.0f * kTiledTileWorld, 1.0f / 60.0f,
                         UneditedTerrainValues(*terrain.Tiled), false, false);
        for (const auto& [coord, tile] : terrain.Tiled->Tiles)
        {
            if (tile && tile->LodState == TileLodState::Coarse)
                ExpectTileMatchesUntiledBase(*tile, *terrain.Tiled, terrain.Oracle, 16, terrain.Label);
            else if (tile && tile->LodState == TileLodState::Full)
                ExpectTileMatchesUntiledBase(*tile, *terrain.Tiled, terrain.Oracle, 128, terrain.Label);
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
}

// Streams every terrain until all are Full, then checks each Full tile carries the full job's
// normal map. Stops at the first frame that showed a terrain the wrong ground.
void StreamUntilFullAndExpectOwnGround(TileStreamingManager& streaming, TerrainService& svc,
                                       std::span<const StreamedTiledTerrain> terrains)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!AllTerrainsFull(terrains) && std::chrono::steady_clock::now() < deadline &&
           !::testing::Test::HasFailure())
        StreamOneFrame(streaming, svc, terrains);
    ASSERT_FALSE(::testing::Test::HasFailure()) << "a terrain showed another terrain's ground";

    for (const StreamedTiledTerrain& terrain : terrains)
    {
        ASSERT_TRUE(AllTilesFull(*terrain.Tiled))
            << terrain.Label << ": the tiles did not stream in within the deadline";
        for (const auto& [coord, tile] : terrain.Tiled->Tiles)
        {
            const uint32 w = tile->Heightfield().GetWidth();
            const uint32 h = tile->Heightfield().GetHeight();
            EXPECT_EQ(tile->NormalmapWidth, w) << terrain.Label;
            EXPECT_EQ(tile->NormalmapHeight, h) << terrain.Label;
            EXPECT_EQ(tile->Normalmap.size(), static_cast<size_t>(w) * h * 4)
                << terrain.Label << ": tile (" << coord.X << "," << coord.Z << ") has no full normal map";
        }
    }
}
} // namespace

namespace
{
// A 33 x 33 decoded heightmap whose samples rise along +X from 0 to 1200 (meters at Height Scale 1),
// seeded into the service's decode cache.
GUID SeedRampHeightmap(TerrainService& svc)
{
    const GUID heightmapGuid = GUID::Generate();
    Terrain::HeightfieldData ramp(33, 33);
    for (uint32 z = 0; z < 33; ++z)
        for (uint32 x = 0; x < 33; ++x)
            ramp.SetSample(x, z, 1200.0f * static_cast<float32>(x) / 32.0f);
    svc.SeedDecodedHeightmapForTests(heightmapGuid, ramp);
    return heightmapGuid;
}
} // namespace

// A tiled heightmap terrain has its heightmap's range from its creation: a 0 to 1200 m heightmap at
// Height Scale 1 reports [0, 1200] m before any tile is resident, and the tiles' arrival keeps it. So the
// default rules are placed once, and no arrival places them again (each new placement re-splats every tile).
TEST(TerrainHeightRange, ATiledHeightmapTerrainHasItsHeightmapsRangeBeforeAnyTile)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = SeedRampHeightmap(svc);

    TiledTerrainConfig cfg = MakeBaseTestTiledConfig(
        svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, heightmapGuid));
    cfg.HeightScale = 1.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    TerrainTests::PlaceTiledTerrainCorner(*tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);

    Components::Terrain terrain{};
    terrain.HeightScale = 1.0f;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    const TerrainHeightRangeMeters before = svc.GetHeightRangeMeters(terrain, std::nullopt);
    EXPECT_FLOAT_EQ(before.Min, 0.0f);
    EXPECT_FLOAT_EQ(before.Max, 1200.0f) << "with no tile resident the range is not the heightmap's";

    // The default rules, placed from the range before the first tile as provisioning places them.
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), terrain);
    world.AddComponentImmediate(world.CreateEntity(), MakeDefaultTerrainSurfaceRules(before.Min, before.Max));

    JobSystem::WorkStealingThreadPool pool(4);
    TileStreamingManager streaming(&pool);
    const std::vector<Mathematics::WorldPosition> cameras{
        {kBaseTerrainOriginX + kTiledTileWorld, 50.0f, kBaseTerrainOriginZ + 0.5f * kTiledTileWorld}};
    uint32 rulePlacements = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!AllTilesFull(*tiled) && std::chrono::steady_clock::now() < deadline)
    {
        streaming.Update(handle, *tiled, svc, cameras, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                         4.0f * kTiledTileWorld, 1.0f / 60.0f, UneditedTerrainValues(*tiled), false, false);
        rulePlacements += PlaceProvisionedSurfaceRules(world);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_TRUE(AllTilesFull(*tiled)) << "the tiles did not stream in within the deadline";

    const TerrainHeightRangeMeters after = svc.GetHeightRangeMeters(terrain, std::nullopt);
    EXPECT_FLOAT_EQ(after.Min, 0.0f);
    EXPECT_FLOAT_EQ(after.Max, 1200.0f) << "the tiles' arrival moved the range";
    EXPECT_EQ(rulePlacements, 0u) << "a tile arrival moved the range, so the default rules were placed again";
}

// A full bake derives the range from the resident tiles; on a heightmap terrain the heightmap's range
// stays in it. Only tile (0, 0) is resident, and its heights reach 600 of the heightmap's 1200.
TEST(TerrainHeightRange, AFullBakeKeepsTheHeightmapsRange)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = SeedRampHeightmap(svc);

    const TiledTerrainConfig cfg = MakeBaseTestTiledConfig(
        svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, heightmapGuid));
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    TerrainTests::PlaceTiledTerrainCorner(*tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);
    svc.LoadTile(handle, TileCoord{0, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const auto terrainEntity = CreateTiledTerrainEntity(world, handle, 2);
    auto* terrain = world.GetComponentForWrite<Components::Terrain>(terrainEntity);
    terrain->BaseSource = Components::TerrainBaseSource::HeightmapAsset;
    terrain->TerrainAssetGuid.Set(heightmapGuid);
    auto* terrainXf = world.GetComponentForWrite<Components::WorldTransform>(terrainEntity);
    terrainXf->Position.X = kBaseTerrainOriginX + kTiledTileWorld;
    terrainXf->Position.Z = kBaseTerrainOriginZ + 0.5f * kTiledTileWorld;
    // A height edit in tile (0, 0): the modifier system's full bake.
    CreateFlattenModifier(world, kBaseTerrainOriginX + 0.5f * kTiledTileWorld,
                          kBaseTerrainOriginZ + 0.5f * kTiledTileWorld, 20.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    const uint32 center = static_cast<uint32>(0.5f * kTiledTileWorld);
    ASSERT_NEAR(Tile(tiled, 0, 0)->Heightfield().GetSample(center, center), 20.0f / kTiledHeightScale, 1.0e-4f)
        << "the bake did not run";
    ASSERT_NEAR(Tile(tiled, 0, 0)->CachedMaxH, 600.0f, 0.5f);
    EXPECT_FLOAT_EQ(tiled->CachedGlobalMinH, 0.0f);
    EXPECT_FLOAT_EQ(tiled->CachedGlobalMaxH, 1200.0f) << "the bake narrowed the range to the resident tile";
}

namespace
{
// A flat 2 x 1 tiled terrain at the base tests' corner, its entity in `world`, and the default rows on an entity of
// their own. No tile is resident.
struct RangeScene
{
    TiledTerrainHandle Handle;
    TiledTerrainData* Tiled = nullptr;
    ECS::EntityHandle TerrainEntity;
    ECS::EntityHandle RulesEntity;
};

RangeScene MakeRangeScene(TerrainService& svc, ECS::World& world)
{
    RangeScene scene;
    scene.Handle = svc.CreateTiledTerrain(
        MakeBaseTestTiledConfig(svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::Flat, GUID{})));
    scene.Tiled = svc.GetTiledTerrainData(scene.Handle);
    if (!scene.Tiled)
        return scene;
    TerrainTests::PlaceTiledTerrainCorner(*scene.Tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);
    RegisterModifierLifecycleEvents(world);
    scene.TerrainEntity = CreateTiledTerrainEntity(world, scene.Handle, 2);
    auto* terrainXf = world.GetComponentForWrite<Components::WorldTransform>(scene.TerrainEntity);
    terrainXf->Position.X = kBaseTerrainOriginX + kTiledTileWorld;
    terrainXf->Position.Z = kBaseTerrainOriginZ + 0.5f * kTiledTileWorld;
    scene.RulesEntity = world.CreateEntity();
    world.AddComponentImmediate(scene.RulesEntity, MakeDefaultTerrainSurfaceRules(0.0f, 1.0f));
    return scene;
}

// The X of the center of tile (tileX, 0) of the range scene.
float32 RangeSceneTileCenterX(int32 tileX)
{
    return kBaseTerrainOriginX + (static_cast<float32>(tileX) + 0.5f) * kTiledTileWorld;
}

constexpr float32 kRangeSceneCenterZ = kBaseTerrainOriginZ + 0.5f * kTiledTileWorld;

// The range of the scene's terrain, in meters.
TerrainHeightRangeMeters RangeOf(const RangeScene& scene, const ECS::World& world)
{
    return TerrainService::Get().GetHeightRangeMeters(*world.GetComponent<Components::Terrain>(scene.TerrainEntity),
                                                      std::nullopt);
}

// One engine tick of the parts that the range reads: the lifecycle swap, the modifier system, then the rows.
TerrainHeightRangeMeters RangeAfterUpdate(const RangeScene& scene, ECS::World& world, TerrainModifierSystem& system)
{
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    PlaceProvisionedSurfaceRules(world);
    return RangeOf(scene, world);
}

// RangeAfterUpdate on a world with a job pool: the evaluation of an edit runs as a job, and the update after it ends
// takes its result.
TerrainHeightRangeMeters RangeAfterJobs(const RangeScene& scene, ECS::World& world, TerrainModifierSystem& system)
{
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    system.WaitForComposedRangesForTests();
    return RangeAfterUpdate(scene, world, system);
}

// Expects the default rows on `rulesEntity` to equal `placed`; `label` names the state.
void ExpectRowsUnmoved(const ECS::World& world, ECS::EntityHandle rulesEntity,
                       const Components::TerrainSurfaceRulesEffect& placed, const char* label)
{
    const auto* rows = world.GetComponent<Components::TerrainSurfaceRulesEffect>(rulesEntity);
    EXPECT_EQ(rows->RuleCount, placed.RuleCount) << label;
    EXPECT_EQ(0, std::memcmp(rows->Rules, placed.Rules, sizeof(placed.Rules)))
        << label << ": the rows moved (snow from " << placed.Rules[3].Conditions[0].Min << " m to "
        << rows->Rules[3].Conditions[0].Min << " m)";
}
} // namespace

// The default rows follow the ground that a height volume raises above the base: a flatten to twice the Height Scale
// on a flat terrain puts the range at [0, 2 x Height Scale] m with no tile resident, and the snow row starts where
// that range puts it.
TEST(TerrainHeightRange, AHeightVolumeAboveTheBaseSetsWhereTheSnowRowStarts)
{
    ScopedTerrainService scoped;
    ECS::World world;
    const RangeScene scene = MakeRangeScene(TerrainService::Get(), world);
    ASSERT_NE(scene.Tiled, nullptr);
    constexpr float32 kRaisedMeters = 2.0f * kTiledHeightScale;
    CreateFlattenModifier(world, RangeSceneTileCenterX(0), kRangeSceneCenterZ, kRaisedMeters);

    TerrainModifierSystem system;
    const TerrainHeightRangeMeters range = RangeAfterUpdate(scene, world, system);
    EXPECT_FLOAT_EQ(range.Min, 0.0f);
    EXPECT_NEAR(range.Max, kRaisedMeters, 1.0e-3f) << "the range does not hold the ground that the volume raises";

    const Components::TerrainSurfaceRulesEffect expected = MakeDefaultTerrainSurfaceRules(0.0f, kRaisedMeters);
    const auto* rows = world.GetComponent<Components::TerrainSurfaceRulesEffect>(scene.RulesEntity);
    EXPECT_NEAR(rows->Rules[3].Conditions[0].Min, expected.Rules[3].Conditions[0].Min, 1.0e-3f)
        << "the snow row does not start where the range with the volume puts it";
}

// Adding, moving and removing a height volume are edits: each one's evaluation runs as a job, and the update after it
// ends moves the range.
TEST(TerrainHeightRange, AddingMovingAndRemovingAHeightVolumeMovesTheRange)
{
    ScopedTerrainService scoped;
    ECS::World world;
    JobSystem::WorkStealingThreadPool pool(4);
    world.SetJobSystem(&pool);
    const RangeScene scene = MakeRangeScene(TerrainService::Get(), world);
    ASSERT_NE(scene.Tiled, nullptr);
    constexpr float32 kRaisedMeters = 2.0f * kTiledHeightScale;
    TerrainModifierSystem system;
    EXPECT_FLOAT_EQ(RangeAfterJobs(scene, world, system).Max, kTiledHeightScale)
        << "with no volume the range is not the base's";

    const ECS::EntityHandle volume =
        CreateFlattenModifier(world, RangeSceneTileCenterX(0), kRangeSceneCenterZ, kRaisedMeters);
    EXPECT_NEAR(RangeAfterJobs(scene, world, system).Max, kRaisedMeters, 1.0e-3f)
        << "adding the volume did not move the range";

    world.GetComponentForWrite<Components::WorldTransform>(volume)->Position.X =
        kBaseTerrainOriginX - 4.0f * kTiledTileWorld;
    EXPECT_FLOAT_EQ(RangeAfterJobs(scene, world, system).Max, kTiledHeightScale)
        << "moving the volume off the terrain did not move the range";

    world.GetComponentForWrite<Components::WorldTransform>(volume)->Position.X = RangeSceneTileCenterX(1);
    EXPECT_NEAR(RangeAfterJobs(scene, world, system).Max, kRaisedMeters, 1.0e-3f)
        << "moving the volume back onto the terrain did not move the range";

    world.DestroyEntityImmediate(volume);
    EXPECT_FLOAT_EQ(RangeAfterJobs(scene, world, system).Max, kTiledHeightScale)
        << "removing the volume did not move the range";
}

// The rows of a loaded scene are placed once, from the composed range: while the tiled set has none yet the placement
// waits, and the first modifier update evaluates it and places the rows from it before it bakes.
TEST(TerrainHeightRange, TheFirstPlacementAfterALoadUsesTheComposedRange)
{
    ScopedTerrainService scoped;
    ECS::World world;
    const RangeScene scene = MakeRangeScene(TerrainService::Get(), world);
    ASSERT_NE(scene.Tiled, nullptr);
    constexpr float32 kRaisedMeters = 2.0f * kTiledHeightScale;
    CreateFlattenModifier(world, RangeSceneTileCenterX(0), kRangeSceneCenterZ, kRaisedMeters);
    // The rows on a Global volume, as a terrain's provisioning makes them: the gather reads them into the stack.
    const ECS::EntityHandle rulesVolume = CreateGlobalRulesVolume(world, MakeDefaultTerrainSurfaceRules(0.0f, 1.0f));
    const Components::TerrainSurfaceRulesEffect atLoad =
        *world.GetComponent<Components::TerrainSurfaceRulesEffect>(rulesVolume);

    EXPECT_EQ(PlaceProvisionedSurfaceRules(world), 0u) << "the rows were placed before the set had a composed range";
    ExpectRowsUnmoved(world, rulesVolume, atLoad, "before the first modifier update");

    TerrainModifierSystem system;
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    const Components::TerrainSurfaceRulesEffect expected = MakeDefaultTerrainSurfaceRules(0.0f, kRaisedMeters);
    const auto* rows = world.GetComponent<Components::TerrainSurfaceRulesEffect>(rulesVolume);
    EXPECT_NEAR(rows->Rules[3].Conditions[0].Min, expected.Rules[3].Conditions[0].Min, 1.0e-3f)
        << "the first update did not place the rows from the composed range";
    EXPECT_EQ(PlaceProvisionedSurfaceRules(world), 0u) << "the first placement was not the rows' final place";

    // The stack that the update bakes and publishes holds the placed rows, so no splat reads the rows of the load.
    ASSERT_NE(scene.Tiled->GatheredModifierStack, nullptr);
    const auto& blocks = scene.Tiled->GatheredModifierStack->ResolvedRuleBlocks;
    ASSERT_EQ(blocks.size(), 1u);
    EXPECT_NEAR(blocks.front().Rules[3].Conditions[0].Min, expected.Rules[3].Conditions[0].Min, 1.0e-3f)
        << "the update baked from the rows of the load: the placed rows reach the next gather only";
}

namespace
{
// The longest that the held evaluation and the test wait for each other.
constexpr auto kHoldTimeout = std::chrono::seconds(60);

// A flat height function that holds each row it fills while `hold` is set, after it sets `entered`.
class HoldingFlatFunction final : public ITerrainHeightFunction
{
public:
    HoldingFlatFunction(const std::atomic<bool>& hold, std::atomic<bool>& entered)
        : m_Hold(hold)
        , m_Entered(entered)
    {
    }
    void HeightRow(float32, std::span<const float32>, float32, std::span<float32> outMeters) const override
    {
        std::fill(outMeters.begin(), outMeters.end(), 0.0f);
        if (!m_Hold.load())
            return;
        m_Entered.store(true);
        const auto deadline = std::chrono::steady_clock::now() + kHoldTimeout;
        while (m_Hold.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
    }
    TerrainHeightRange HeightRange(float32, float32, float32, float32, float32) const override { return {}; }

private:
    const std::atomic<bool>& m_Hold;
    std::atomic<bool>& m_Entered;
};

// The top of the height range of the terrain on `terrainEntity`, in meters.
float32 RangeMaxOf(const ECS::World& world, ECS::EntityHandle terrainEntity)
{
    return TerrainService::Get()
        .GetHeightRangeMeters(*world.GetComponent<Components::Terrain>(terrainEntity), std::nullopt)
        .Max;
}

// The flatten target of `volume`, set as an edit that the next modifier update gathers.
void SetFlattenTarget(ECS::World& world, ECS::EntityHandle volume, float32 targetMeters)
{
    world.GetComponentForWrite<Components::TerrainFlattenEffect>(volume)->TargetHeight = targetMeters;
    world.SwapLifecycleEvents();
}
} // namespace

// An edit made while the evaluation of an earlier edit runs waits for it, and the earlier range still lands when it
// finishes, so a run of edits (a drag) moves the range while it runs.
TEST(TerrainHeightRange, ARangeThatFinishesWhileANewerEditWaitsStillLands)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    std::atomic<bool> hold{false};
    std::atomic<bool> entered{false};
    TiledTerrainBase base;
    base.Source = Components::TerrainBaseSource::Function;
    base.HeightFunction =
        std::make_shared<RevocableTerrainHeightFunction>(std::make_unique<HoldingFlatFunction>(hold, entered));
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(MakeBaseTestTiledConfig(std::move(base)));
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    TerrainTests::PlaceTiledTerrainCorner(*tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);

    ECS::World world;
    JobSystem::WorkStealingThreadPool pool(4);
    world.SetJobSystem(&pool);
    RegisterModifierLifecycleEvents(world);
    const auto terrainEntity = CreateTiledTerrainEntity(world, handle, 2);
    auto* terrain = world.GetComponentForWrite<Components::Terrain>(terrainEntity);
    terrain->BaseSource = Components::TerrainBaseSource::Function;
    auto* terrainXf = world.GetComponentForWrite<Components::WorldTransform>(terrainEntity);
    terrainXf->Position.X = kBaseTerrainOriginX + kTiledTileWorld;
    terrainXf->Position.Z = kBaseTerrainOriginZ + 0.5f * kTiledTileWorld;
    const ECS::EntityHandle volume =
        CreateFlattenModifier(world, RangeSceneTileCenterX(0), kRangeSceneCenterZ, 2.0f * kTiledHeightScale);
    world.SwapLifecycleEvents();
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NEAR(RangeMaxOf(world, terrainEntity), 2.0f * kTiledHeightScale, 1.0e-3f)
        << "the first evaluation did not hold the volume";

    hold.store(true);
    SetFlattenTarget(world, volume, 3.0f * kTiledHeightScale);
    system.Update(world, 1.0f / 60.0f);
    const auto deadline = std::chrono::steady_clock::now() + kHoldTimeout;
    while (!entered.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    ASSERT_TRUE(entered.load()) << "the evaluation of the first edit did not start";
    SetFlattenTarget(world, volume, 4.0f * kTiledHeightScale);
    system.Update(world, 1.0f / 60.0f);
    hold.store(false);

    system.WaitForComposedRangesForTests();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(RangeMaxOf(world, terrainEntity), 3.0f * kTiledHeightScale, 1.0e-3f)
        << "the range of the first edit was dropped while the second edit waited";
    system.WaitForComposedRangesForTests();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(RangeMaxOf(world, terrainEntity), 4.0f * kTiledHeightScale, 1.0e-3f)
        << "the range of the second edit did not land";
}

namespace
{
// The probe of one station reads the ground at three points before the volume and three after it.
constexpr uint32 kPointReadsOfOneStation = 6;

// Flat ground whose point reads (rows of one sample: the flatten-wall measure reads its ground point by point) are
// counted, and wait while `hold` is set. Rows of more samples (the bake, the composed range) neither wait nor count.
class HoldingPointReads final : public ITerrainHeightFunction
{
public:
    HoldingPointReads(const std::atomic<bool>& hold, std::atomic<uint32>& reads)
        : m_Hold(hold)
        , m_Reads(reads)
    {
    }
    void HeightRow(float32, std::span<const float32> x, float32, std::span<float32> outMeters) const override
    {
        std::fill(outMeters.begin(), outMeters.end(), 0.0f);
        if (x.size() != 1)
            return;
        m_Reads.fetch_add(1);
        const auto deadline = std::chrono::steady_clock::now() + kHoldTimeout;
        while (m_Hold.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
    }
    TerrainHeightRange HeightRange(float32, float32, float32, float32, float32) const override { return {}; }

private:
    const std::atomic<bool>& m_Hold;
    std::atomic<uint32>& m_Reads;
};

// A tiled terrain on the ground of HoldingPointReads under a circle that fills 128 m with an 8 m falloff (a wall), in
// a world with a pool, whose modifier system measures the walls as the Editor's does. The first measure has landed.
class FlattenWallJobScene
{
    // First, so it ends last: the system's jobs and the world use it.
    JobSystem::WorkStealingThreadPool m_Pool{4};

public:
    FlattenWallJobScene()
    {
        TiledTerrainBase base;
        base.Source = Components::TerrainBaseSource::Function;
        base.HeightFunction =
            std::make_shared<RevocableTerrainHeightFunction>(std::make_unique<HoldingPointReads>(Hold, Reads));
        const TiledTerrainHandle handle =
            TerrainService::Get().CreateTiledTerrain(MakeBaseTestTiledConfig(std::move(base)));
        Tiled = TerrainService::Get().GetTiledTerrainData(handle);
        TerrainTests::PlaceTiledTerrainCorner(*Tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);
        World.SetJobSystem(&m_Pool);
        RegisterModifierLifecycleEvents(World);
        const auto terrainEntity = CreateTiledTerrainEntity(World, handle, 2);
        World.GetComponentForWrite<Components::Terrain>(terrainEntity)->BaseSource =
            Components::TerrainBaseSource::Function;
        auto* terrainXf = World.GetComponentForWrite<Components::WorldTransform>(terrainEntity);
        terrainXf->Position.X = kBaseTerrainOriginX + kTiledTileWorld;
        terrainXf->Position.Z = kBaseTerrainOriginZ + 0.5f * kTiledTileWorld;
        Volume = CreateFlattenModifier(World, RangeSceneTileCenterX(0), kRangeSceneCenterZ, 2.0f * kTiledHeightScale);
        World.SwapLifecycleEvents();
        System.SetFlattenWallsMeasured(true);
        System.Update(World, 1.0f / 60.0f);
        System.WaitForFlattenWallsForTests();
        System.Update(World, 1.0f / 60.0f);
    }

    // Holds the point reads, sets the fill to `targetMeters` and starts its measure: true when the measure is inside
    // its first read.
    bool StartAHeldMeasure(float32 targetMeters)
    {
        Reads.store(0);
        Hold.store(true);
        SetFlattenTarget(World, Volume, targetMeters);
        System.Update(World, 1.0f / 60.0f);
        const auto deadline = std::chrono::steady_clock::now() + kHoldTimeout;
        while (Reads.load() == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        return Reads.load() > 0;
    }

    // Lets the held read go and waits for the running measure to end: the point reads that it made, the held one
    // included.
    uint32 ReleaseAndWait()
    {
        Hold.store(false);
        System.WaitForFlattenWallsForTests();
        return Reads.load();
    }

    std::atomic<bool> Hold{false};
    std::atomic<uint32> Reads{0};
    ECS::World World;
    TiledTerrainData* Tiled = nullptr;
    ECS::EntityHandle Volume{};
    TerrainModifierSystem System;
};
} // namespace

// A world reset (a scene load) while a flatten-wall measure runs on the pool stops the measure at its next station,
// and its walls never land on the terrain.
TEST(TerrainFlattenWall, AWorldResetWhileAMeasureRunsDropsItsWalls)
{
    ScopedTerrainService scoped;
    FlattenWallJobScene scene;
    ASSERT_EQ(scene.Tiled->FlattenWalls.size(), 1u) << "the first measure on the pool did not land";

    ASSERT_TRUE(scene.StartAHeldMeasure(3.0f * kTiledHeightScale)) << "the measure of the edit did not start";
    const uint64 revision = FlattenWallRevision();
    scene.World.Clear();
    scene.System.Update(scene.World, 1.0f / 60.0f);
    EXPECT_LE(scene.ReleaseAndWait(), kPointReadsOfOneStation) << "the measure read on after the world reset";

    scene.System.WaitForComposedRangesForTests();
    scene.System.Update(scene.World, 1.0f / 60.0f);
    EXPECT_EQ(FlattenWallRevision(), revision) << "the measure of the old world landed after the reset";
}

// A newer edit of the same terrain stops the running measure at its next station; the measure of the newer edit then
// runs and lands.
TEST(TerrainFlattenWall, ANewerEditStopsTheRunningMeasure)
{
    ScopedTerrainService scoped;
    FlattenWallJobScene scene;
    ASSERT_EQ(scene.Tiled->FlattenWalls.size(), 1u) << "the first measure on the pool did not land";

    ASSERT_TRUE(scene.StartAHeldMeasure(3.0f * kTiledHeightScale)) << "the measure of the first edit did not start";
    SetFlattenTarget(scene.World, scene.Volume, 4.0f * kTiledHeightScale);
    scene.System.Update(scene.World, 1.0f / 60.0f);
    EXPECT_LE(scene.ReleaseAndWait(), kPointReadsOfOneStation) << "the measure of the first edit read on";

    scene.System.Update(scene.World, 1.0f / 60.0f);
    scene.System.WaitForFlattenWallsForTests();
    scene.System.Update(scene.World, 1.0f / 60.0f);
    ASSERT_EQ(scene.Tiled->FlattenWalls.size(), 1u) << "the measure of the newer edit did not land";
    EXPECT_NEAR(scene.Tiled->FlattenWalls.front().DropMeters, 4.0f * kTiledHeightScale, 0.01f);
}

// A row that a user edited or typed in meters keeps its band when a volume moves the range.
TEST(TerrainHeightRange, ARowThatAUserEditedKeepsItsBandWhenTheRangeChanges)
{
    ScopedTerrainService scoped;
    ECS::World world;
    const RangeScene scene = MakeRangeScene(TerrainService::Get(), world);
    ASSERT_NE(scene.Tiled, nullptr);
    auto* typed = world.GetComponentForWrite<Components::TerrainSurfaceRulesEffect>(scene.RulesEntity);
    typed->Rules[3].Conditions[0].Min = 40.0f;
    typed->ProvisionedDefaults = false;
    const Components::TerrainSurfaceRulesEffect edited = *typed;
    TerrainModifierSystem system;
    EXPECT_FLOAT_EQ(RangeAfterUpdate(scene, world, system).Max, kTiledHeightScale);

    CreateFlattenModifier(world, RangeSceneTileCenterX(0), kRangeSceneCenterZ, 2.0f * kTiledHeightScale);
    ASSERT_NEAR(RangeAfterUpdate(scene, world, system).Max, 2.0f * kTiledHeightScale, 1.0e-3f)
        << "the volume did not move the range";
    ExpectRowsUnmoved(world, scene.RulesEntity, edited, "after the range moved");
    EXPECT_FALSE(world.GetComponent<Components::TerrainSurfaceRulesEffect>(scene.RulesEntity)->ProvisionedDefaults);
}

// #8913: the default rows of a tiled terrain do not follow the resident tiles. Two flattens raise the ground of each
// tile above the base's band before any tile is resident (an edit, which may move the rows). Then the tiles become
// resident one by one, and one leaves again, and the rows stay where the edit put them.
TEST(TerrainHeightRange, ATiledTerrainsDefaultRowsDoNotDependOnTheResidentTiles)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    ECS::World world;
    const RangeScene scene = MakeRangeScene(svc, world);
    ASSERT_NE(scene.Tiled, nullptr);
    const float32 flattenMeters[] = {2.0f * kTiledHeightScale, 3.0f * kTiledHeightScale};
    for (int32 tileX = 0; tileX < 2; ++tileX)
        CreateFlattenModifier(world, RangeSceneTileCenterX(tileX), kRangeSceneCenterZ, flattenMeters[tileX]);
    TerrainModifierSystem system;
    RangeAfterUpdate(scene, world, system);
    const Components::TerrainSurfaceRulesEffect noTile =
        *world.GetComponent<Components::TerrainSurfaceRulesEffect>(scene.RulesEntity);

    const char* const loadLabels[] = {"tile (0, 0) resident", "every tile resident"};
    for (int32 tileX = 0; tileX < 2; ++tileX)
    {
        svc.LoadTile(scene.Handle, TileCoord{tileX, 0})->LodState = TileLodState::Full;
        RangeAfterUpdate(scene, world, system);
        ASSERT_GE(scene.Tiled->CachedGlobalMaxH * kTiledHeightScale, flattenMeters[tileX] - 0.5f)
            << loadLabels[tileX] << ": the bake did not raise the resident range";
        ExpectRowsUnmoved(world, scene.RulesEntity, noTile, loadLabels[tileX]);
    }
    svc.UnloadTile(scene.Handle, TileCoord{1, 0});
    RangeAfterUpdate(scene, world, system);
    ExpectRowsUnmoved(world, scene.RulesEntity, noTile, "tile (1, 0) unloaded");
}

namespace
{
// A 2 x 1 tiled terrain with the Generated noise base at the base tests' corner, its entity in `world`, a flatten
// that raises tile (0, 0) to twice the Height Scale, a Displace noise and a stamp on tile (1, 0), and one modifier
// update, so the gathered stack is published on the set. No tile is resident.
struct ComposedRangeScene
{
    TiledTerrainHandle Handle;
    TiledTerrainData* Tiled = nullptr;
    ECS::EntityHandle TerrainEntity;
};

ComposedRangeScene MakeComposedRangeScene(TerrainService& svc, ECS::World& world, TerrainModifierSystem& system)
{
    ComposedRangeScene scene;
    scene.Handle = svc.CreateTiledTerrain(MakeBaseTestTiledConfig(TerrainTests::GeneratedNoiseBase()));
    scene.Tiled = svc.GetTiledTerrainData(scene.Handle);
    if (!scene.Tiled)
        return scene;
    TerrainTests::PlaceTiledTerrainCorner(*scene.Tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);
    RegisterModifierLifecycleEvents(world);
    scene.TerrainEntity = CreateTiledTerrainEntity(world, scene.Handle, 2);
    auto* terrainXf = world.GetComponentForWrite<Components::WorldTransform>(scene.TerrainEntity);
    terrainXf->Position.X = kBaseTerrainOriginX + kTiledTileWorld;
    terrainXf->Position.Z = kBaseTerrainOriginZ + 0.5f * kTiledTileWorld;
    const float32 centerZ = kBaseTerrainOriginZ + 0.5f * kTiledTileWorld;
    CreateFlattenModifier(world, kBaseTerrainOriginX + 0.5f * kTiledTileWorld, centerZ, 2.0f * kTiledHeightScale);
    CreateNoiseModifier(world, kBaseTerrainOriginX + 1.3f * kTiledTileWorld, centerZ);
    CreateStampModifier(world, kBaseTerrainOriginX + 1.7f * kTiledTileWorld, centerZ, GUID{});
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    return scene;
}

// The largest change of `heights` between two neighbouring samples along X and along Z, row-major, `countX` wide.
std::pair<float32, float32> LargestNeighbourSteps(const std::vector<float32>& heights, uint32 countX, uint32 countZ)
{
    float32 stepX = 0.0f;
    float32 stepZ = 0.0f;
    for (uint32 z = 0; z < countZ; ++z)
        for (uint32 x = 0; x < countX; ++x)
        {
            const float32 h = heights[static_cast<std::size_t>(z) * countX + x];
            if (x + 1 < countX)
                stepX = std::max(stepX, std::abs(heights[static_cast<std::size_t>(z) * countX + x + 1] - h));
            if (z + 1 < countZ)
                stepZ = std::max(stepZ, std::abs(heights[static_cast<std::size_t>(z + 1) * countX + x] - h));
        }
    return {stepX, stepZ};
}
} // namespace

// The composed range equals the full-resolution composition at the grid's points and lies inside it. It misses the
// full range by at most half a grid step times the sum of the largest neighbour steps along X and along Z.
TEST(TerrainComposedRange, TheCoarseRangeLiesInsideTheFullResolutionRange)
{
    ScopedTerrainService scoped;
    ECS::World world;
    TerrainModifierSystem system;
    const ComposedRangeScene scene = MakeComposedRangeScene(TerrainService::Get(), world, system);
    ASSERT_NE(scene.Tiled, nullptr);
    ASSERT_NE(scene.Tiled->ComposedGroundKey, 0u) << "the update did not evaluate the set's first composed range";
    const TerrainHeightRange coarse = scene.Tiled->ComposedGroundNormalizedRange;

    const TiledTerrainConfig& config = scene.Tiled->Config;
    const uint32 countX = config.TilesPerAxisX * (config.TileConfig.HeightmapWidth - 1) + 1;
    const uint32 countZ = config.TilesPerAxisZ * (config.TileConfig.HeightmapHeight - 1) + 1;
    std::vector<float32> fine;
    ASSERT_TRUE(system.ComposeTiledGroundBlock(*scene.Tiled, kTiledHeightScale, 0.0f, 0, 0, countX, countZ, fine));
    const auto [fineLowest, fineHighest] = std::minmax_element(fine.begin(), fine.end());
    ASSERT_GT(*fineHighest, 1.9f) << "the flatten did not raise the composed ground";

    const uint32 stride = TerrainModifierSystemTestAccess::ComposedRangeStride(config);
    EXPECT_EQ(stride, 4u) << "a 2048-sample side takes every fourth sample for at most 512 steps";
    // The grid's samples are the full composition's samples at every stride-th lattice point, bit for bit.
    float32 gridLowest = std::numeric_limits<float32>::max();
    float32 gridHighest = std::numeric_limits<float32>::lowest();
    for (uint32 z = 0; z < countZ; z += stride)
        for (uint32 x = 0; x < countX; x += stride)
        {
            gridLowest = std::min(gridLowest, fine[static_cast<std::size_t>(z) * countX + x]);
            gridHighest = std::max(gridHighest, fine[static_cast<std::size_t>(z) * countX + x]);
        }
    EXPECT_EQ(std::bit_cast<uint32>(coarse.Min), std::bit_cast<uint32>(gridLowest));
    EXPECT_EQ(std::bit_cast<uint32>(coarse.Max), std::bit_cast<uint32>(gridHighest));
    const auto [stepX, stepZ] = LargestNeighbourSteps(fine, countX, countZ);
    const float32 bound = 0.5f * static_cast<float32>(stride) * (stepX + stepZ);
    EXPECT_GE(coarse.Min, *fineLowest);
    EXPECT_LE(coarse.Max, *fineHighest);
    EXPECT_LE(*fineHighest - coarse.Max, bound) << "the grid misses the top by more than the rise over half a step";
    EXPECT_LE(coarse.Min - *fineLowest, bound) << "the grid misses the bottom by more than the fall over half a step";
}

// The tiles of the grid compose on the job system; one worker and many give the same two floats as no pool.
TEST(TerrainComposedRange, TheRangeIsTheSameWithOneAndWithManyJobThreads)
{
    ScopedTerrainService scoped;
    ECS::World world;
    TerrainModifierSystem system;
    const ComposedRangeScene scene = MakeComposedRangeScene(TerrainService::Get(), world, system);
    ASSERT_NE(scene.Tiled, nullptr);
    ASSERT_NE(scene.Tiled->GatheredModifierStack, nullptr);
    const std::vector<ResolvedModifier>& modifiers = scene.Tiled->GatheredModifierStack->AppliedModifiers;
    ASSERT_FALSE(modifiers.empty());

    const std::optional<TerrainHeightRange> onCaller = TerrainModifierSystemTestAccess::ComposedNormalizedRange(
        scene.Tiled->GetPlacement(), kTiledHeightScale, 0.0f, modifiers, nullptr);
    ASSERT_TRUE(onCaller.has_value());
    for (const uint32 workers : {1u, 8u})
    {
        JobSystem::WorkStealingThreadPool pool(workers);
        const std::optional<TerrainHeightRange> onPool = TerrainModifierSystemTestAccess::ComposedNormalizedRange(
            scene.Tiled->GetPlacement(), kTiledHeightScale, 0.0f, modifiers, &pool);
        ASSERT_TRUE(onPool.has_value());
        EXPECT_EQ(std::bit_cast<uint32>(onPool->Min), std::bit_cast<uint32>(onCaller->Min)) << workers << " workers";
        EXPECT_EQ(std::bit_cast<uint32>(onPool->Max), std::bit_cast<uint32>(onCaller->Max)) << workers << " workers";
    }
}

// #3012: a scene with two tiled terrains (a near field inside an outer terrain) crashed the
// editor seconds after load: two full jobs wrote one tile result, one freeing the normal map
// the other was filling. The extraction system drives ONE streaming manager for every tiled
// terrain, once per terrain per frame; this is that call pattern, with terrains of different
// ground. At every Update each terrain's resident tiles hold its own ground (a result
// streamed for the other terrain never lands in it), and both reach Full detail with the
// full job's normal map.
TEST(TerrainRegionBake, OneStreamingManagerStreamsTwoTiledTerrains)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);

    const std::array<StreamedTiledTerrain, 2> terrains{
        ProvisionStreamedTerrain(svc, "heightmap terrain", TerrainBaseSource::HeightmapAsset, heightmapGuid),
        ProvisionStreamedTerrain(svc, "flat terrain", TerrainBaseSource::Flat, heightmapGuid)};
    ASSERT_NE(terrains[0].Tiled, nullptr);
    ASSERT_NE(terrains[1].Tiled, nullptr);

    JobSystem::WorkStealingThreadPool pool(4);
    TileStreamingManager streaming(&pool);
    StreamUntilFullAndExpectOwnGround(streaming, svc, terrains);
}

namespace
{
// Streams `terrains` until terrains[0] has a Coarse tile: the frame its full job was dispatched,
// so that job is still running. Returns false if it never got there.
bool StreamUntilAFullJobIsInFlight(TileStreamingManager& streaming, TerrainService& svc,
                                   std::span<const StreamedTiledTerrain> terrains)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!AnyTileCoarse(*terrains[0].Tiled) && std::chrono::steady_clock::now() < deadline &&
           !::testing::Test::HasFailure())
        StreamOneFrame(streaming, svc, terrains);
    return AnyTileCoarse(*terrains[0].Tiled);
}

// Re-provisions terrains[0] while its full job runs: the slot takes a flat terrain (other ground
// at the same tile coordinates), optionally after Forget, as the extraction system does. Then
// both terrains must stream to Full on their own ground.
void ReuseTheSlotWhileItsJobsRun(bool forgetFirst)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);

    std::array<StreamedTiledTerrain, 2> terrains{
        ProvisionStreamedTerrain(svc, "retired terrain", TerrainBaseSource::HeightmapAsset, heightmapGuid),
        ProvisionStreamedTerrain(svc, "flat terrain", TerrainBaseSource::Flat, heightmapGuid)};
    ASSERT_NE(terrains[0].Tiled, nullptr);
    ASSERT_NE(terrains[1].Tiled, nullptr);

    JobSystem::WorkStealingThreadPool pool(4);
    TileStreamingManager streaming(&pool);
    ASSERT_TRUE(StreamUntilAFullJobIsInFlight(streaming, svc, terrains))
        << "the terrain never reached its full stage";

    const uint32 slot = terrains[0].Handle.Index;
    if (forgetFirst)
        streaming.Forget(slot);
    svc.DestroyTiledTerrain(terrains[0].Handle);
    terrains[0] = ProvisionStreamedTerrain(svc, "the slot's next terrain", TerrainBaseSource::Flat, heightmapGuid);
    ASSERT_NE(terrains[0].Tiled, nullptr);
    ASSERT_EQ(terrains[0].Handle.Index, slot) << "the slot was not reused, so the test proves nothing";

    StreamUntilFullAndExpectOwnGround(streaming, svc, terrains);
}

// Occupies the pool's only worker until `gate` is released, and returns once it is running, so
// the next jobs submitted stay queued.
void HoldTheOnlyWorker(JobSystem::WorkStealingThreadPool& pool, std::shared_future<void> gate)
{
    auto running = std::make_shared<std::atomic<bool>>(false);
    pool.Submit([gate, running]() {
        running->store(true);
        gate.wait();
    });
    while (!running->load())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
} // namespace

// Forgetting a terrain whose jobs are still running (its re-provision or teardown, through
// ForgetTiledTerrain): each job owns the result it writes, so it finishes into memory nothing
// else holds; none of its output reaches the terrain that next takes the slot; and the other
// terrain streams on undisturbed.
TEST(TerrainRegionBake, AForgottenTerrainsRunningJobsNeverReachTheSlotsNextTerrain)
{
    ReuseTheSlotWhileItsJobsRun(true);
}

// The same reuse with no Forget (a teardown the extraction system has not seen yet): the new
// generation in the slot alone starts it from fresh streaming state, so the old terrain's
// running jobs still never reach it.
TEST(TerrainRegionBake, ANewTerrainInARecycledSlotNeverSeesTheOldTerrainsJobs)
{
    ReuseTheSlotWhileItsJobsRun(false);
}

// Forget drops every tile the terrain was streaming, including the ones whose jobs still run.
TEST(TerrainRegionBake, ForgetDropsEveryTileTheTerrainWasStreaming)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);

    const std::array<StreamedTiledTerrain, 1> terrains{
        ProvisionStreamedTerrain(svc, "forgotten terrain", TerrainBaseSource::HeightmapAsset, heightmapGuid)};
    ASSERT_NE(terrains[0].Tiled, nullptr);

    JobSystem::WorkStealingThreadPool pool(4);
    TileStreamingManager streaming(&pool);
    ASSERT_TRUE(StreamUntilAFullJobIsInFlight(streaming, svc, terrains))
        << "the terrain never reached its full stage";

    streaming.Forget(terrains[0].Handle.Index);
    const TileStreamingManager::Stats stats = streaming.GetStats();
    EXPECT_EQ(stats.TilesActive + stats.TilesLoading + stats.TilesPending, 0u)
        << "Forget left the terrain's streaming state behind";
}

namespace
{
// The tiles that the streaming asks for, for an eye at `offset` from the corner of the 2 x 1 streamed
// terrain placed at (`cornerX`, `cornerZ`), sorted. The first Update asks with the only worker held;
// then the Updates collect each tile they integrate until no asked tile waits.
std::vector<TileCoord> TilesAskedFor(TerrainService& svc, const GUID& heightmapGuid, float32 cornerX,
                                     float32 cornerZ, const Mathematics::Vector3F64& offset, float32 radius)
{
    const StreamedTiledTerrain terrain =
        ProvisionStreamedTerrain(svc, "terrain", Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    if (!terrain.Tiled)
        return {};
    TerrainTests::PlaceTiledTerrainCorner(*terrain.Tiled, cornerX, cornerZ);
    const Mathematics::WorldPosition eye{cornerX + offset.X, offset.Y, cornerZ + offset.Z};
    const Mathematics::Vector3 viewDirection{0.0f, 0.0f, 1.0f};

    JobSystem::WorkStealingThreadPool pool(1);
    TileStreamingManager streaming(&pool);
    std::promise<void> gate;
    HoldTheOnlyWorker(pool, gate.get_future().share());
    streaming.Update(terrain.Handle, *terrain.Tiled, svc, std::span(&eye, 1), viewDirection, radius, 1.0f / 60.0f,
                     UneditedTerrainValues(*terrain.Tiled), false, false);
    gate.set_value();

    FlatSet<TileCoord> asked;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (std::chrono::steady_clock::now() < deadline)
    {
        for (const TileCoord coord :
             streaming.Update(terrain.Handle, *terrain.Tiled, svc, std::span(&eye, 1), viewDirection, radius,
                              1.0f / 60.0f, UneditedTerrainValues(*terrain.Tiled), false, false))
            asked.Insert(coord);
        const TileStreamingManager::Stats stats = streaming.GetStats();
        if (asked.Size() > 0 && stats.TilesPending + stats.TilesLoading == 0)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    streaming.Forget(terrain.Handle.Index);
    svc.DestroyTiledTerrain(terrain.Handle);
    return std::vector<TileCoord>(asked.begin(), asked.end());
}
} // namespace

// Tile streaming asks for the tiles around the exact eye: 300 km out it asks for the same tiles as the
// same layout at the base-test corner. The eye is 0.01 m short of a 32-bit value, and the center of the
// second tile lies 5 mm past the streaming radius, so an eye rounded to 32 bits asks for that tile too.
TEST(TerrainRegionBake, StreamingAsksForTheSameTilesAroundAnEye300KilometersOutAsAtTheOrigin)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);

    // 299,008 m and 299,520 m are 32-bit values; the eye's X, 299,519.99 m, is not.
    constexpr float32 kFarCornerX = 299008.0f;
    constexpr float32 kFarCornerZ = 299520.0f;
    const Mathematics::Vector3F64 offset{0.5 * kTiledTileWorld - 0.01, 50.0, 0.5 * kTiledTileWorld};
    const float32 radius = kTiledTileWorld + 0.005f;

    const std::vector<TileCoord> underTheEye{TileCoord{0, 0}};
    EXPECT_EQ(TilesAskedFor(svc, heightmapGuid, kBaseTerrainOriginX, kBaseTerrainOriginZ, offset, radius), underTheEye)
        << "at the base-test corner only the tile under the eye is in reach";
    EXPECT_EQ(TilesAskedFor(svc, heightmapGuid, kFarCornerX, kFarCornerZ, offset, radius), underTheEye)
        << "300 km out the eye asked for other tiles than at the origin";
}

// One terrain, the #3012 double writer without a second terrain: a tile's coarse result is
// delivered, the tile unloads before it integrates, and the tile is requested again with a
// new job that has not run yet. The old result must not integrate into the new request (it
// would also dispatch the full job onto the Result the new coarse job is about to write).
// One worker held by a gate keeps the new jobs queued, and an integration budget of 0 lets
// exactly one result integrate per Update, so the order is deterministic.
TEST(TerrainRegionBake, AStaleCoarseResultNeverIntegratesIntoARerequestedTile)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);
    const StreamedTiledTerrain terrain =
        ProvisionStreamedTerrain(svc, "terrain", TerrainBaseSource::HeightmapAsset, heightmapGuid);
    ASSERT_NE(terrain.Tiled, nullptr);

    JobSystem::WorkStealingThreadPool pool(1);
    StreamingConfig config;
    config.IntegrationBudgetMs = 0.0f;
    config.IntegrationBudgetMsTeleport = 0.0f;
    config.TeleportThreshold = 1.0e9f; // the far camera below is a move, not a teleport
    TileStreamingManager streaming(&pool, config);
    CameraTeleportWindow teleport(config.TeleportThreshold, config.TeleportFullDetailWait);
    const std::array<Rendering::ViewId, 1> viewIds{1u};

    const float32 radius = 2.0f * kTiledTileWorld;
    const std::vector<Mathematics::WorldPosition> nearCamera{
        {kBaseTerrainOriginX + kTiledTileWorld, 50.0f, kBaseTerrainOriginZ + 0.5f * kTiledTileWorld}};
    const std::vector<Mathematics::WorldPosition> farCamera{
        {kBaseTerrainOriginX + 9.0f * kTiledTileWorld, 50.0f, kBaseTerrainOriginZ + 0.5f * kTiledTileWorld}};
    const Mathematics::Vector3 forward{0.0f, 0.0f, 1.0f};
    constexpr float32 kDeltaTime = 1.0f / 60.0f;
    const TileComposeTerrainValues values = UneditedTerrainValues(*terrain.Tiled);

    // Frame 1, near: both tiles request their coarse jobs; once released, both deliver.
    std::promise<void> firstGate;
    HoldTheOnlyWorker(pool, firstGate.get_future().share());
    EXPECT_TRUE(streaming
                    .Update(terrain.Handle, *terrain.Tiled, svc, nearCamera, forward, radius, kDeltaTime, values, false,
                            teleport.Update(viewIds, nearCamera, nullptr, kDeltaTime))
                    .empty())
        << "frame 1 integrated before any job ran";
    firstGate.set_value();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (pool.GetPendingTasksApprox() != 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_EQ(pool.GetPendingTasksApprox(), 0u) << "the coarse jobs did not finish";

    // Frame 2, far: one result integrates (its full job queues behind the gate), then both
    // tiles unload; the other coarse result stays delivered and unintegrated.
    std::promise<void> secondGate;
    HoldTheOnlyWorker(pool, secondGate.get_future().share());
    EXPECT_EQ(streaming
                  .Update(terrain.Handle, *terrain.Tiled, svc, farCamera, forward, radius, kDeltaTime, values, false,
                          teleport.Update(viewIds, farCamera, nullptr, kDeltaTime))
                  .size(),
              1u)
        << "frame 2 should integrate exactly one coarse result (integration budget 0)";

    // Frame 3, near: both tiles are requested again with new jobs that cannot run yet.
    const std::vector<TileCoord>& integrated =
        streaming.Update(terrain.Handle, *terrain.Tiled, svc, nearCamera, forward, radius, kDeltaTime, values, false,
                         teleport.Update(viewIds, nearCamera, nullptr, kDeltaTime));
    EXPECT_TRUE(integrated.empty())
        << "frame 3 integrated " << integrated.size()
        << " stale result(s) into a re-requested tile whose own job has not run";
    secondGate.set_value();
}

namespace
{
// One result the streaming manager integrated: the tile, the detail it brought, and whether
// teleport mode was on in that frame.
struct TileArrival
{
    int32 TileX = 0;
    TileLodState Lod = TileLodState::Coarse;
    bool DuringTeleport = false;
};

// Runs one Update through the shared CameraTeleportWindow and appends integrated tiles to `arrivals`.
void StreamAndRecordArrivals(TileStreamingManager& streaming, CameraTeleportWindow& teleport, TerrainService& svc,
                             const StreamedTiledTerrain& terrain, const Mathematics::Vector3& camera,
                             std::vector<TileArrival>& arrivals)
{
    const std::array<Rendering::ViewId, 1> viewIds{1u};
    const std::vector<Mathematics::WorldPosition> cameras{Mathematics::WorldPosition::FromVector3(camera)};
    const bool teleportActive = teleport.Update(viewIds, cameras, nullptr, 1.0f / 60.0f);
    const std::vector<TileCoord> integrated = streaming.Update(
        terrain.Handle, *terrain.Tiled, svc, cameras, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
        2.0f * kTiledTileWorld, 1.0f / 60.0f, UneditedTerrainValues(*terrain.Tiled), false, teleportActive);
    const bool active = streaming.GetStats().TeleportModeActive;
    for (const TileCoord& coord : integrated)
        arrivals.push_back({coord.X, terrain.Tiled->Tiles.at(coord)->LodState, active});
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}

uint32 CountArrivals(std::span<const TileArrival> arrivals, int32 tileX, TileLodState lod)
{
    return static_cast<uint32>(std::ranges::count_if(
        arrivals, [tileX, lod](const TileArrival& a) { return a.TileX == tileX && a.Lod == lod; }));
}

// Where the camera goes while the upgrade waits, and where it stays after the slot frees.
enum class WaitingCamera
{
    Still,
    JumpsInRange,
    JumpsOutOfRangeAndBack
};

// A 2 x 1 terrain with one job slot. Tile 0's upgrade waits while a held worker keeps tile 1's
// coarse job in the slot for `heldRefreshes` Updates. Records every arrival until both tiles are Full.
void StreamWithAWaitingUpgrade(uint32 heldRefreshes, WaitingCamera waitingMove,
                               std::vector<TileArrival>& arrivals)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);
    const StreamedTiledTerrain terrain =
        ProvisionStreamedTerrain(svc, "terrain", TerrainBaseSource::HeightmapAsset, heightmapGuid);
    ASSERT_NE(terrain.Tiled, nullptr);

    JobSystem::WorkStealingThreadPool pool(1);
    StreamingConfig config;
    config.MaxConcurrentJobs = 1;
    config.TeleportThreshold = 0.25f * kTiledTileWorld;
    TileStreamingManager streaming(&pool, config);
    CameraTeleportWindow teleport(config.TeleportThreshold, config.TeleportFullDetailWait);

    // Tile 0's center is 0.25 tiles from the camera and tile 1's 0.75 tiles. Both jumps pass the
    // teleport threshold. The far jump puts tile 0 2.5 tiles away: outside the streaming radius of
    // 2 tiles, inside the unload radius of 3 tiles.
    const Mathematics::Vector3 camera{
        kBaseTerrainOriginX + 0.75f * kTiledTileWorld, 50.0f, kBaseTerrainOriginZ + 0.5f * kTiledTileWorld};
    const Mathematics::Vector3 nearJumpCamera = camera + Mathematics::Vector3{0.0f, 0.0f, 0.4f * kTiledTileWorld};
    const Mathematics::Vector3 farJumpCamera = camera + Mathematics::Vector3{2.25f * kTiledTileWorld, 0.0f, 0.0f};
    Mathematics::Vector3 waitingCamera = camera;
    Mathematics::Vector3 finalCamera = camera;
    if (waitingMove == WaitingCamera::JumpsInRange)
    {
        waitingCamera = nearJumpCamera;
        finalCamera = nearJumpCamera;
    }
    else if (waitingMove == WaitingCamera::JumpsOutOfRangeAndBack)
    {
        waitingCamera = farJumpCamera;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (arrivals.empty() && std::chrono::steady_clock::now() < deadline)
        StreamAndRecordArrivals(streaming, teleport, svc, terrain, camera, arrivals);
    ASSERT_EQ(arrivals.size(), 1u) << "tile 0's coarse result did not arrive on its own";

    std::promise<void> gate;
    HoldTheOnlyWorker(pool, gate.get_future().share());
    StreamAndRecordArrivals(streaming, teleport, svc, terrain, camera, arrivals);
    const TileStreamingManager::Stats requestFrame = streaming.GetStats();
    EXPECT_EQ(requestFrame.TilesLoading, 1u) << "tile 1's coarse job did not take the only slot";
    EXPECT_EQ(requestFrame.TilesPending, 1u) << "tile 0's upgrade was not requested";
    for (uint32 refresh = 0; refresh < heldRefreshes; ++refresh)
        StreamAndRecordArrivals(streaming, teleport, svc, terrain, waitingCamera, arrivals);
    gate.set_value();

    while (!AllTilesFull(*terrain.Tiled) && std::chrono::steady_clock::now() < deadline)
    {
        StreamAndRecordArrivals(streaming, teleport, svc, terrain, finalCamera, arrivals);
        const TileStreamingManager::Stats stats = streaming.GetStats();
        if (stats.TeleportModeActive && CountArrivals(arrivals, 1, TileLodState::Coarse) > 0)
        {
            EXPECT_EQ(stats.TilesLoading, 0u) << "a job ran in teleport mode with both tiles resident";
        }
    }
    ASSERT_TRUE(AllTilesFull(*terrain.Tiled)) << "the tiles did not reach Full within the deadline";
}

void ExpectOneCoarseAndOneFullArrivalPerTile(std::span<const TileArrival> arrivals)
{
    for (int32 tileX = 0; tileX < 2; ++tileX)
    {
        EXPECT_EQ(CountArrivals(arrivals, tileX, TileLodState::Coarse), 1u)
            << "tile " << tileX << " was loaded coarse again";
        EXPECT_EQ(CountArrivals(arrivals, tileX, TileLodState::Full), 1u) << "tile " << tileX;
    }
}

// The Updates after the last camera jump until the first full job or upgrade request, and their summed delta.
struct FullDetailWait
{
    uint32 Updates = 0;
    float32 Seconds = 0.0f;
};

// A 2 x 1 terrain loads both tiles Coarse while the camera jumps every Update. After the last jump
// the camera stays still, and each Update takes `deltaTime`, the first one `firstDeltaTime` when given.
// The streamer waits `fullDetailWait` after a jump.
void MeasureFullDetailWaitAfterAJump(float32 deltaTime, FullDetailWait& wait,
                                     std::chrono::duration<float32> fullDetailWait = StreamingConfig{}.TeleportFullDetailWait,
                                     std::optional<float32> firstDeltaTime = std::nullopt)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);
    const StreamedTiledTerrain terrain =
        ProvisionStreamedTerrain(svc, "terrain", TerrainBaseSource::HeightmapAsset, heightmapGuid);
    ASSERT_NE(terrain.Tiled, nullptr);

    JobSystem::WorkStealingThreadPool pool(1);
    StreamingConfig config;
    config.MaxConcurrentJobs = 1;
    config.TeleportThreshold = 0.25f * kTiledTileWorld;
    config.TeleportFullDetailWait = fullDetailWait;
    TileStreamingManager streaming(&pool, config);
    CameraTeleportWindow teleport(config.TeleportThreshold, config.TeleportFullDetailWait);
    const std::array<Rendering::ViewId, 1> viewIds{1u};

    // The two camera positions are 0.4 tiles apart, past the teleport threshold.
    const Mathematics::Vector3 camera{
        kBaseTerrainOriginX + 0.75f * kTiledTileWorld, 50.0f, kBaseTerrainOriginZ + 0.5f * kTiledTileWorld};
    const std::vector<std::vector<Mathematics::WorldPosition>> cameras{
        {Mathematics::WorldPosition::FromVector3(camera)},
        {Mathematics::WorldPosition::FromVector3(camera + Mathematics::Vector3{0.0f, 0.0f, 0.4f * kTiledTileWorld})}};
    size_t at = 0;
    float32 updateDelta = deltaTime;
    const auto update = [&] {
        const bool teleportActive = teleport.Update(viewIds, cameras[at], nullptr, updateDelta);
        streaming.Update(terrain.Handle, *terrain.Tiled, svc, cameras[at], Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                         2.0f * kTiledTileWorld, updateDelta, UneditedTerrainValues(*terrain.Tiled), false,
                         teleportActive);
    };

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    update();
    do
    {
        at = 1 - at;
        update();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while ((!AllTilesCoarse(*terrain.Tiled) || streaming.GetStats().TilesLoading > 0) &&
             std::chrono::steady_clock::now() < deadline);
    ASSERT_TRUE(AllTilesCoarse(*terrain.Tiled)) << "the tiles did not load Coarse within the deadline";
    ASSERT_TRUE(streaming.GetStats().TeleportModeActive) << "the last jump did not start teleport mode";

    while (wait.Updates < 1000u)
    {
        updateDelta = wait.Updates == 0u ? firstDeltaTime.value_or(deltaTime) : deltaTime;
        update();
        ++wait.Updates;
        wait.Seconds += updateDelta;
        const TileStreamingManager::Stats stats = streaming.GetStats();
        if (stats.TilesLoading > 0 || stats.TilesPending > 0)
            return;
    }
    FAIL() << "no full-detail upgrade was asked for after the jump";
}
} // namespace

// An upgrade that finds no free job slot waits; the next priority refresh keeps it an upgrade,
// so the tile gets its full job when the slot frees and no second coarse job.
TEST(TileStreaming, AnUpgradeThatWaitsForAJobSlotLoadsFullDetailNext)
{
    std::vector<TileArrival> arrivals;
    ASSERT_NO_FATAL_FAILURE(StreamWithAWaitingUpgrade(0, WaitingCamera::Still, arrivals));
    ExpectOneCoarseAndOneFullArrivalPerTile(arrivals);
}

// The same upgrade waits through several refreshes and stays an upgrade through each of them.
TEST(TileStreaming, AnUpgradeStaysAnUpgradeAcrossSeveralRefreshes)
{
    std::vector<TileArrival> arrivals;
    ASSERT_NO_FATAL_FAILURE(StreamWithAWaitingUpgrade(5, WaitingCamera::Still, arrivals));
    ExpectOneCoarseAndOneFullArrivalPerTile(arrivals);
}

// A new tile takes the slot before a waiting upgrade of a nearer tile: after tile 0's coarse
// arrival, tile 1's coarse result arrives before tile 0's full result.
TEST(TileStreaming, ANewTileDispatchesBeforeAWaitingUpgrade)
{
    std::vector<TileArrival> arrivals;
    ASSERT_NO_FATAL_FAILURE(StreamWithAWaitingUpgrade(0, WaitingCamera::Still, arrivals));
    ASSERT_GE(arrivals.size(), 2u);
    EXPECT_EQ(arrivals[1].TileX, 1);
    EXPECT_EQ(arrivals[1].Lod, TileLodState::Coarse);
}

// Teleport mode loads coarse only. A waiting upgrade gets no job while it lasts: the tile keeps
// its coarse data, is not loaded coarse again, and gets its full job after teleport mode ends.
TEST(TileStreaming, AWaitingUpgradeGetsNoJobWhileTeleportModeLoadsCoarseOnly)
{
    std::vector<TileArrival> arrivals;
    ASSERT_NO_FATAL_FAILURE(StreamWithAWaitingUpgrade(1, WaitingCamera::JumpsInRange, arrivals));
    ExpectOneCoarseAndOneFullArrivalPerTile(arrivals);
    for (const TileArrival& arrival : arrivals)
    {
        if (arrival.Lod == TileLodState::Full)
        {
            EXPECT_FALSE(arrival.DuringTeleport) << "tile " << arrival.TileX << " loaded full detail in teleport mode";
        }
    }
}

// A teleport takes the waiting tile out of the streaming radius but not out of the unload
// radius. The tile stays resident at Coarse, and after the camera comes back it loads Full only.
TEST(TileStreaming, AWaitingUpgradeOutsideTheStreamingRadiusInTeleportModeStaysResidentAtCoarse)
{
    std::vector<TileArrival> arrivals;
    ASSERT_NO_FATAL_FAILURE(StreamWithAWaitingUpgrade(1, WaitingCamera::JumpsOutOfRangeAndBack, arrivals));
    ExpectOneCoarseAndOneFullArrivalPerTile(arrivals);
}

// After a camera jump, full detail waits the same time at any frame rate: at 30 and at 120 Updates
// a second the first upgrade is asked for at the Update that ends half a second after the jump.
TEST(TileStreaming, FullDetailWaitsTheSameTimeAfterAJumpAtAnyFrameRate)
{
    FullDetailWait at30;
    FullDetailWait at120;
    ASSERT_NO_FATAL_FAILURE(MeasureFullDetailWaitAfterAJump(1.0f / 30.0f, at30));
    ASSERT_NO_FATAL_FAILURE(MeasureFullDetailWaitAfterAJump(1.0f / 120.0f, at120));
    ::testing::Test::RecordProperty("waitSecondsAt30", std::to_string(at30.Seconds));
    ::testing::Test::RecordProperty("waitSecondsAt120", std::to_string(at120.Seconds));

    EXPECT_EQ(at30.Updates, 15u);
    EXPECT_EQ(at120.Updates, 60u);
}

// Long frames do not end the wait in one Update: the coarse loads keep at least five Updates after the jump.
TEST(TileStreaming, LongFramesAfterAJumpLeaveTheCoarseLoadsFiveUpdates)
{
    FullDetailWait wait;
    ASSERT_NO_FATAL_FAILURE(MeasureFullDetailWaitAfterAJump(1.0f, wait));
    EXPECT_GE(wait.Updates, 5u);
}

// The wait is the configured time, counted from the Update after the jump: 0.25 s at 1/16 s is 4 Updates.
TEST(TileStreaming, FullDetailWaitsTheConfiguredTimeFromTheUpdateAfterTheJump)
{
    FullDetailWait wait;
    ASSERT_NO_FATAL_FAILURE(MeasureFullDetailWaitAfterAJump(1.0f / 16.0f, wait, std::chrono::milliseconds(250)));
    EXPECT_EQ(wait.Updates, 4u);
}

// An Update whose delta is not above 0 counts no wait time: after a NaN or a negative first Update,
// 0.25 s at 1/16 s ends the wait 4 Updates later.
TEST(TileStreaming, AnUpdateWithADeltaNotAboveZeroCountsNoWaitTime)
{
    for (const float32 firstDeltaTime : {std::numeric_limits<float32>::quiet_NaN(), -1.0f})
    {
        FullDetailWait wait;
        ASSERT_NO_FATAL_FAILURE(
            MeasureFullDetailWaitAfterAJump(1.0f / 16.0f, wait, std::chrono::milliseconds(250), firstDeltaTime));
        EXPECT_EQ(wait.Updates, 5u) << "first delta " << firstDeltaTime;
    }
}

namespace
{
// A row of flat tiles, one tile more than the streaming has job slots, streamed by one worker.
class StreamedTileRow
{
public:
    static constexpr int32 kFirstJobs = static_cast<int32>(StreamingConfig{}.MaxConcurrentJobs);
    static constexpr int32 kTiles = kFirstJobs + 1;

    explicit StreamedTileRow(const StreamingConfig& config) : m_Streaming(&m_Pool, config)
    {
        TerrainService& service = TerrainService::Get();
        TiledTerrainConfig terrain = MakeBaseTestTiledConfig(
            service.ResolveTiledTerrainBase(Components::TerrainBaseSource::Flat, GUID{}));
        terrain.WorldSizeX = static_cast<float32>(kTiles) * kTiledTileWorld;
        m_Handle = service.CreateTiledTerrain(terrain);
        m_Tiled = service.GetTiledTerrainData(m_Handle);
        TerrainTests::PlaceTiledTerrainCorner(*m_Tiled, 0.0, 0.0);
    }

    // One Update with the eye `eyeTiles` tiles along the row and every tile in front of it and in reach. Returns the
    // tiles that arrived, in order.
    std::vector<TileArrival> Update(float32 eyeTiles, bool teleport = false)
    {
        const Mathematics::WorldPosition eye{eyeTiles * kTiledTileWorld, 50.0f, 0.0f};
        std::vector<TileArrival> arrivals;
        for (const TileCoord coord :
             m_Streaming.Update(m_Handle, *m_Tiled, TerrainService::Get(), std::span(&eye, 1),
                                Mathematics::Vector3{0.0f, 0.0f, 1.0f}, 2.0f * kTiles * kTiledTileWorld, 1.0f / 60.0f,
                                UneditedTerrainValues(*m_Tiled), false, teleport))
            arrivals.push_back({coord.X, m_Tiled->Tiles.at(coord)->LodState, teleport});
        return arrivals;
    }

    // Asks for the tiles nearest to tile 0, one for each job slot, and waits until every one of them has its result.
    void FinishTheFirstJobs(bool teleport = false)
    {
        std::promise<void> gate;
        HoldTheOnlyWorker(m_Pool, gate.get_future().share());
        EXPECT_TRUE(Update(0.5f, teleport).empty()) << "a tile arrived before any job ran";
        EXPECT_EQ(m_Streaming.GetStats().TilesLoading, static_cast<uint32>(kFirstJobs));
        gate.set_value();
        FinishTheJobs();
    }

    void FinishTheJobs()
    {
        ASSERT_TRUE(Tests::HoldsBeforeHangGuard([this] { return m_Pool.GetPendingTasksApprox() == 0u; }));
    }

    JobSystem::WorkStealingThreadPool& Pool() { return m_Pool; }
    const TiledTerrainData& Tiled() const { return *m_Tiled; }

private:
    ScopedTerrainService m_Service;
    TiledTerrainHandle m_Handle;
    TiledTerrainData* m_Tiled = nullptr;
    JobSystem::WorkStealingThreadPool m_Pool{1};
    TileStreamingManager m_Streaming;
};
} // namespace

// Eight tiles finish together while the camera crosses them. Each frame takes no more than its tile budget, the tiles
// nearest to where the camera is now first, so the extraction never uploads the eight in one frame.
TEST(TileStreaming, TilesThatFinishTogetherArriveAFewAFrameNearestFirst)
{
    const StreamingConfig config = TerrainTests::StreamingConfigBoundByTilesOnly();
    for (const bool teleport : {false, true})
    {
        SCOPED_TRACE(teleport ? "teleport" : "walk");
        const std::size_t tilesPerFrame =
            teleport ? config.TilesIntegratedPerFrameTeleport : config.TilesIntegratedPerFrame;
        StreamedTileRow row(config);
        ASSERT_NO_FATAL_FAILURE(row.FinishTheFirstJobs(teleport));

        // The worker is held, so only those eight results can arrive. The eye is 0.25 tiles from the center of the
        // last of them, so they lie farther from it one after the other.
        std::promise<void> gate;
        HoldTheOnlyWorker(row.Pool(), gate.get_future().share());
        const float32 eyeTiles = static_cast<float32>(StreamedTileRow::kFirstJobs) - 0.75f;
        int32 expected = StreamedTileRow::kFirstJobs - 1;
        for (uint32 frame = 0; expected >= 0; ++frame)
        {
            const std::vector<TileArrival> arrivals = row.Update(eyeTiles, teleport);
            ASSERT_EQ(arrivals.size(), std::min(tilesPerFrame, static_cast<std::size_t>(expected) + 1u))
                << "frame " << frame;
            for (const TileArrival& arrival : arrivals)
                EXPECT_EQ(arrival.TileX, expected--) << "frame " << frame;
        }
    }
}

// The longest wait of a finished tile: the time budget lets one tile through a frame, and the camera moves on to
// tiles that finish meanwhile and lie nearer. The tiles that already wait still go first, so the last of them arrives
// in the frame that its place in the queue gives it, and in the end every tile asked for arrived Coarse and Full.
TEST(TileStreaming, AFinishedTileWaitsBehindTheEarlierOnesOnlyAndIsNeverDropped)
{
    StreamingConfig config;
    config.IntegrationBudgetMs = 0.0f;
    StreamedTileRow row(config);
    ASSERT_NO_FATAL_FAILURE(row.FinishTheFirstJobs());

    const float32 eyeTiles = static_cast<float32>(StreamedTileRow::kTiles) - 0.5f;
    std::vector<TileArrival> arrivals;
    for (int32 frame = 0; frame < StreamedTileRow::kFirstJobs; ++frame)
    {
        const std::vector<TileArrival> arrived = row.Update(eyeTiles);
        ASSERT_EQ(arrived.size(), 1u) << "frame " << frame;
        EXPECT_EQ(arrived[0].TileX, StreamedTileRow::kFirstJobs - 1 - frame) << "frame " << frame;
        EXPECT_EQ(arrived[0].Lod, TileLodState::Coarse) << "frame " << frame;
        arrivals.push_back(arrived[0]);
        ASSERT_NO_FATAL_FAILURE(row.FinishTheJobs());
    }

    // Each tile arrives twice, one arrival a frame; a frame more for each dispatch that waits for a free slot.
    constexpr int32 kMostFrames = 4 * StreamedTileRow::kTiles;
    for (int32 frame = 0; frame < kMostFrames && !AllTilesFull(row.Tiled()); ++frame)
    {
        std::ranges::copy(row.Update(eyeTiles), std::back_inserter(arrivals));
        ASSERT_NO_FATAL_FAILURE(row.FinishTheJobs());
    }
    for (int32 tileX = 0; tileX < StreamedTileRow::kTiles; ++tileX)
    {
        EXPECT_EQ(CountArrivals(arrivals, tileX, TileLodState::Coarse), 1u) << "tile " << tileX;
        EXPECT_EQ(CountArrivals(arrivals, tileX, TileLodState::Full), 1u) << "tile " << tileX;
    }
}

// Tile streaming and page residency share one 3D camera-cut rule: a vertical cut past
// StreamingConfig::TeleportThreshold enters tile streaming teleport mode, while a smaller vertical move does not.
TEST(TileStreaming, AVerticalCameraCutEntersTeleportModeThroughTheSharedDetector)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);
    const StreamedTiledTerrain terrain =
        ProvisionStreamedTerrain(svc, "terrain", TerrainBaseSource::HeightmapAsset, heightmapGuid);
    ASSERT_NE(terrain.Tiled, nullptr);

    JobSystem::WorkStealingThreadPool pool(1);
    StreamingConfig config;
    config.TeleportThreshold = 0.25f * kTiledTileWorld;
    config.TeleportFullDetailWait = std::chrono::milliseconds(100);
    TileStreamingManager streaming(&pool, config);
    CameraTeleportWindow teleport(config.TeleportThreshold, config.TeleportFullDetailWait);

    const std::array<Rendering::ViewId, 1> viewIds{1u};
    const Mathematics::Vector3 basePos{
        kBaseTerrainOriginX + 0.75f * kTiledTileWorld, 50.0f, kBaseTerrainOriginZ + 0.5f * kTiledTileWorld};
    const std::vector<Mathematics::WorldPosition> startCameras{Mathematics::WorldPosition::FromVector3(basePos)};
    const std::vector<Mathematics::WorldPosition> smallVerticalCameras{
        Mathematics::WorldPosition::FromVector3(basePos + Mathematics::Vector3{0.0f, 0.1f * kTiledTileWorld, 0.0f})};
    const std::vector<Mathematics::WorldPosition> verticalCutCameras{
        Mathematics::WorldPosition::FromVector3(basePos + Mathematics::Vector3{0.0f, 0.4f * kTiledTileWorld, 0.0f})};
    const Mathematics::Vector3 forward{0.0f, 0.0f, 1.0f};
    const TileComposeTerrainValues values = UneditedTerrainValues(*terrain.Tiled);

    streaming.Update(terrain.Handle, *terrain.Tiled, svc, startCameras, forward, 2.0f * kTiledTileWorld, 0.05f, values,
                     false, teleport.Update(viewIds, startCameras, nullptr, 0.05f));
    EXPECT_FALSE(streaming.GetStats().TeleportModeActive);

    streaming.Update(terrain.Handle, *terrain.Tiled, svc, smallVerticalCameras, forward, 2.0f * kTiledTileWorld, 0.05f,
                     values, false, teleport.Update(viewIds, smallVerticalCameras, nullptr, 0.05f));
    EXPECT_FALSE(streaming.GetStats().TeleportModeActive) << "vertical move below TeleportThreshold started teleport";

    streaming.Update(terrain.Handle, *terrain.Tiled, svc, verticalCutCameras, forward, 2.0f * kTiledTileWorld, 0.05f,
                     values, false, teleport.Update(viewIds, verticalCutCameras, nullptr, 0.05f));
    EXPECT_TRUE(streaming.GetStats().TeleportModeActive) << "vertical 3D cut past TeleportThreshold did not teleport";

    streaming.Update(terrain.Handle, *terrain.Tiled, svc, verticalCutCameras, forward, 2.0f * kTiledTileWorld, 0.05f,
                     values, false, teleport.Update(viewIds, verticalCutCameras, nullptr, 0.05f));
    EXPECT_TRUE(streaming.GetStats().TeleportModeActive);

    streaming.Update(terrain.Handle, *terrain.Tiled, svc, verticalCutCameras, forward, 2.0f * kTiledTileWorld, 0.05f,
                     values, false, teleport.Update(viewIds, verticalCutCameras, nullptr, 0.05f));
    EXPECT_FALSE(streaming.GetStats().TeleportModeActive) << "teleport mode did not end after TeleportFullDetailWait";
}

// Tile streaming tracks every view independently through CameraTeleportWindow: an OnDemand view skipping a frame
// causes no false cut, and a second view jumping past TeleportThreshold starts teleport mode while view 1 stays put.
TEST(TileStreaming, ASecondViewCameraCutEntersTeleportModeWhileTheFirstViewStaysStill)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);
    const StreamedTiledTerrain terrain =
        ProvisionStreamedTerrain(svc, "terrain", TerrainBaseSource::HeightmapAsset, heightmapGuid);
    ASSERT_NE(terrain.Tiled, nullptr);

    Engine::Renderer::ViewRegistry registry;
    const Rendering::ViewId firstView = registry.AllocateView("First", registry.AllocateCamera("First"));
    const Rendering::ViewId secondView = registry.AllocateView("Second", registry.AllocateCamera("Second"));

    JobSystem::WorkStealingThreadPool pool(1);
    StreamingConfig config;
    config.TeleportThreshold = 0.25f * kTiledTileWorld;
    config.TeleportFullDetailWait = std::chrono::milliseconds(100);
    TileStreamingManager streaming(&pool, config);
    CameraTeleportWindow teleport(config.TeleportThreshold, config.TeleportFullDetailWait);

    const Mathematics::WorldPosition firstPos = Mathematics::WorldPosition::FromVector3(Mathematics::Vector3{
        kBaseTerrainOriginX + 0.5f * kTiledTileWorld, 50.0f, kBaseTerrainOriginZ + 0.5f * kTiledTileWorld});
    const Mathematics::WorldPosition secondPos = Mathematics::WorldPosition::FromVector3(Mathematics::Vector3{
        kBaseTerrainOriginX + 1.5f * kTiledTileWorld, 50.0f, kBaseTerrainOriginZ + 0.5f * kTiledTileWorld});
    const Mathematics::WorldPosition secondJumped =
        secondPos + Mathematics::Vector3{0.0f, 0.0f, 0.4f * kTiledTileWorld};
    const Mathematics::Vector3 forward{0.0f, 0.0f, 1.0f};
    const TileComposeTerrainValues values = UneditedTerrainValues(*terrain.Tiled);

    const std::array<Rendering::ViewId, 2> bothIds{firstView, secondView};
    const std::vector<Mathematics::WorldPosition> initialCameras{firstPos, secondPos};
    streaming.Update(terrain.Handle, *terrain.Tiled, svc, initialCameras, forward, 2.0f * kTiledTileWorld, 0.05f,
                     values, false, teleport.Update(bothIds, initialCameras, &registry, 0.05f));
    EXPECT_FALSE(streaming.GetStats().TeleportModeActive);

    const std::array<Rendering::ViewId, 1> onlySecondId{secondView};
    const std::vector<Mathematics::WorldPosition> onlySecondCameras{secondPos};
    streaming.Update(terrain.Handle, *terrain.Tiled, svc, onlySecondCameras, forward, 2.0f * kTiledTileWorld, 0.05f,
                     values, false, teleport.Update(onlySecondId, onlySecondCameras, &registry, 0.05f));
    EXPECT_FALSE(streaming.GetStats().TeleportModeActive)
        << "an OnDemand first view skipping a frame caused a false tile-streaming teleport";

    const std::vector<Mathematics::WorldPosition> secondCutCameras{firstPos, secondJumped};
    streaming.Update(terrain.Handle, *terrain.Tiled, svc, secondCutCameras, forward, 2.0f * kTiledTileWorld, 0.05f,
                     values, false, teleport.Update(bothIds, secondCutCameras, &registry, 0.05f));
    EXPECT_TRUE(streaming.GetStats().TeleportModeActive)
        << "second view jumping past TeleportThreshold did not start tile-streaming teleport mode";
}

// The tile grid rounds up to whole tiles, so a footprint that does not divide into them
// leaves the last tile column and row past its edge: 1500 x 1100 m on 1024 m tiles puts
// 548 m of tile column 1 past the +X edge and 948 m of tile row 1 past the +Z edge (the
// lakeside study is 576 m on 1024 m tiles at 2 samples/m). The heightmap covers only the
// footprint, so past it every sample takes the heightmap's edge, the footprint position
// clamped to it. Unclamped, SampleBilinear reads past the heightmap's last column and row.
TEST(TerrainRegionBake, TheTileGridOverhangTakesTheHeightmapsEdge)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);

    TiledTerrainConfig cfg = MakeBaseTestTiledConfig(
        svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, heightmapGuid));
    cfg.WorldSizeX = 1500.0f;
    cfg.WorldSizeZ = 1100.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_EQ(tiled->Config.TileWorldSize, kTiledTileWorld);
    ASSERT_EQ(tiled->Config.TilesPerAxisX, 2u);
    ASSERT_EQ(tiled->Config.TilesPerAxisZ, 2u);
    TerrainTests::PlaceTiledTerrainCorner(*tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);

    // The oracle spans the footprint only (1501 x 1101). Tile column 1 (1024 m to 2048 m
    // in X) reaches 548 m past it and tile row 1 (1024 m to 2048 m in Z) 948 m past it, so
    // most samples of tiles (1, 0), (0, 1) and (1, 1) are overhang, including the last
    // column of tile column 1 and the last row of tile row 1, which
    // ExpectTileMatchesUntiledBase always compares.
    const Terrain::HeightfieldData oracle = MakeUntiledBaseOracle(cfg);
    for (int32 tz = 0; tz < 2; ++tz)
    {
        for (int32 tx = 0; tx < 2; ++tx)
        {
            const TerrainTileData* tile = svc.LoadTile(handle, TileCoord{tx, tz});
            ASSERT_NE(tile, nullptr);
            ExpectTileMatchesUntiledBase(*tile, *tiled, oracle, 37, "tile grid overhang");
        }
    }
    svc.DestroyTiledTerrain(handle);
}

// The extraction system keeps a tiled terrain's base until IsTiledTerrainBaseCurrent says
// the authored base has moved on, then re-provisions the terrain from a fresh
// ResolveTiledTerrainBase. It asks every frame, so the answer comes from lookups, and it
// must change exactly when the ground a tile starts from would: a new source, another
// heightmap asset, or a hot reload of the heightmap (an eviction bumps its content version).
TEST(TerrainRegionBake, ATiledBaseGoesStaleOnlyWhenTheAuthoredBaseChanges)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    const GUID otherHeightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);
    ASSERT_NE(SeedNoiseHeightmap(svc, otherHeightmapGuid), nullptr);

    const TiledTerrainBase base =
        svc.ResolveTiledTerrainBase(TerrainBaseSource::HeightmapAsset, heightmapGuid);
    ASSERT_NE(base.Heightmap, nullptr);
    EXPECT_EQ(base.Heightmap, svc.ResolveHeightmapAsset(heightmapGuid))
        << "the base does not share the decode cache's heightmap";
    EXPECT_TRUE(svc.IsTiledTerrainBaseCurrent(base, TerrainBaseSource::HeightmapAsset, heightmapGuid))
        << "an unchanged base reads as stale, so the terrain would re-provision every frame";
    EXPECT_FALSE(svc.IsTiledTerrainBaseCurrent(base, TerrainBaseSource::Flat, heightmapGuid))
        << "a base source edit went unseen";
    EXPECT_FALSE(svc.IsTiledTerrainBaseCurrent(base, TerrainBaseSource::Function, heightmapGuid))
        << "a base source edit went unseen";
    EXPECT_FALSE(svc.IsTiledTerrainBaseCurrent(base, TerrainBaseSource::HeightmapAsset, otherHeightmapGuid))
        << "a heightmap asset swap went unseen";

    // A hot reload: the eviction makes the base stale, and the base resolved after it is
    // current and holds the new decode.
    ASSERT_TRUE(svc.EvictDecodedHeightmap(heightmapGuid));
    EXPECT_FALSE(svc.IsTiledTerrainBaseCurrent(base, TerrainBaseSource::HeightmapAsset, heightmapGuid))
        << "a hot reload of the heightmap went unseen";
    svc.SeedDecodedHeightmapForTests(heightmapGuid, Terrain::HeightfieldData(33, 33, 0.25f));
    const TiledTerrainBase reloaded =
        svc.ResolveTiledTerrainBase(TerrainBaseSource::HeightmapAsset, heightmapGuid);
    EXPECT_TRUE(svc.IsTiledTerrainBaseCurrent(reloaded, TerrainBaseSource::HeightmapAsset, heightmapGuid))
        << "the base resolved after a reload reads as stale, so the terrain would re-provision every frame";
    ASSERT_NE(reloaded.Heightmap, nullptr);
    EXPECT_FLOAT_EQ(reloaded.Heightmap->GetSample(16, 16), 0.25f);

    // A function or flat base reads no heightmap, so neither an asset edit nor a reload
    // under it makes it stale.
    for (const TerrainBaseSource source : {TerrainBaseSource::Function, TerrainBaseSource::Flat})
    {
        const TiledTerrainBase other = svc.ResolveTiledTerrainBase(source, heightmapGuid);
        EXPECT_EQ(other.Heightmap, nullptr);
        EXPECT_TRUE(svc.IsTiledTerrainBaseCurrent(other, source, otherHeightmapGuid))
            << "a heightmap asset edit made a base that reads no heightmap stale";
        ASSERT_TRUE(svc.EvictDecodedHeightmap(heightmapGuid));
        EXPECT_TRUE(svc.IsTiledTerrainBaseCurrent(other, source, heightmapGuid))
            << "a heightmap reload made a base that reads no heightmap stale";
    }
}

namespace
{

// The lattice that the page driver makes for the decoded heightmap of `tiled` at `originX`
// (RequestTiledTerrainPages): the lattice of the tiles and the decode's mip chain.
PageStreaming::GeneratedHeightLattice DecodedHeightmapLatticeAt(TerrainService& svc, TiledTerrainData& tiled,
                                                                float32 originX)
{
    TerrainTests::PlaceTiledTerrainCorner(tiled, originX, tiled.Corner().ExactZ());
    PageStreaming::GeneratedHeightLattice lattice = MakeGeneratedHeightLattice(tiled);
    lattice.Heightmap = svc.ResolveHeightmapMips(tiled.Config.Base);
    return lattice;
}

} // namespace

// A terrain on a decoded heightmap gets a new page provider at each origin of a drag. Each provider reads the
// one mip chain of the decode, so the drag builds no mips. A reload gives a new chain from the new decode, and
// the stale base gets no chain.
TEST(TerrainRegionBake, EveryOriginOfADecodedHeightmapReadsTheOneMipChainOfItsDecode)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(MakeBaseTestTiledConfig(
        svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, heightmapGuid)));
    TiledTerrainData* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    const PageStreaming::GeneratedHeightPageProvider first(DecodedHeightmapLatticeAt(svc, *tiled, 0.0f));
    const PageStreaming::GeneratedHeightPageProvider moved(DecodedHeightmapLatticeAt(svc, *tiled, 37.5f));
    const std::shared_ptr<const PageStreaming::HeightmapMipChain> chain = first.Lattice().Heightmap;
    ASSERT_NE(chain, nullptr);
    EXPECT_NE(GeneratedHeightIdentity(first.Lattice()), GeneratedHeightIdentity(moved.Lattice()))
        << "the move does not make a new provider";
    EXPECT_EQ(moved.Lattice().Heightmap, chain) << "the provider at the new origin built its own mips";
    EXPECT_EQ(&chain->Mip(0), tiled->Config.Base.Heightmap.get()) << "the chain is not of the base's decode";
    EXPECT_GT(chain->MipCount(), 1u);

    ASSERT_TRUE(svc.EvictDecodedHeightmap(heightmapGuid));
    svc.SeedDecodedHeightmapForTests(heightmapGuid, Terrain::HeightfieldData(33, 33, 0.25f));
    EXPECT_EQ(svc.ResolveHeightmapMips(tiled->Config.Base), nullptr) << "the stale base reads the new decode's mips";
    const TiledTerrainBase reloaded =
        svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, heightmapGuid);
    const std::shared_ptr<const PageStreaming::HeightmapMipChain> reloadedChain = svc.ResolveHeightmapMips(reloaded);
    ASSERT_NE(reloadedChain, nullptr);
    EXPECT_NE(reloadedChain, chain) << "the reload reads the mips of the old decode";
    EXPECT_EQ(&reloadedChain->Mip(0), reloaded.Heightmap.get());
    EXPECT_FLOAT_EQ(reloadedChain->Mip(1).GetSample(8, 8), 0.25f);
    svc.DestroyTiledTerrain(handle);
}

// The extraction system's half of the fix. No suite runs TerrainExtractionSystem::Update's
// tiled path (EditorTests' TerrainMaterialLibraryEditorScene runs Update against a device, on an
// untiled scene). That path provisions every tiled terrain through BuildTiledTerrainConfig and
// decides every re-provision with CompareTiledTerrainConfig and StepTiledReprovision, and the
// three tests below hold those to the rule.
namespace
{
// The component a 2 x 1 tiled terrain (2048 x 1024 m at 1 sample/m) is authored with.
Components::Terrain MakeTiledTerrainComponent(Components::TerrainBaseSource source, const GUID& heightmapGuid)
{
    Components::Terrain terrain;
    terrain.SizeX = 2.0f * kTiledTileWorld;
    terrain.SizeZ = kTiledTileWorld;
    terrain.HeightScale = kTiledHeightScale;
    terrain.SamplesPerMeter = 1.0f;
    terrain.StreamingRadius = 1500.0f;
    terrain.BaseSource = source;
    terrain.TerrainAssetGuid.Set(heightmapGuid);
    return terrain;
}
} // namespace

// THE ISSUE (#2389) at the place it is decided: the config extraction provisions a tiled
// terrain with carries the component's base. Without it every tile of every tiled terrain
// starts from the tile noise again, whatever baseSource says, and every producer test above
// stays green because each builds its config by hand. Checked as a config (each source) and
// end to end for the heightmap: the terrain that config provisions loads its tiles from it.
TEST(TerrainRegionBake, ExtractionProvisionsATiledTerrainWithItsAuthoredBase)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    const auto heightmap = SeedNoiseHeightmap(svc, heightmapGuid);
    ASSERT_NE(heightmap, nullptr);

    for (const TerrainBaseSource source : {TerrainBaseSource::HeightmapAsset, TerrainBaseSource::Flat})
    {
        const Components::Terrain terrain = MakeTiledTerrainComponent(source, heightmapGuid);
        ASSERT_TRUE(Terrain::TerrainNeedsTiling(terrain.SizeX, terrain.SizeZ, terrain.SamplesPerMeter));
        const TiledTerrainConfig cfg = svc.BuildTiledTerrainConfig(terrain, "", std::nullopt);
        EXPECT_EQ(cfg.WorldSizeX, terrain.SizeX);
        EXPECT_EQ(cfg.WorldSizeZ, terrain.SizeZ);
        EXPECT_EQ(cfg.HeightScale, terrain.HeightScale);
        EXPECT_EQ(cfg.SamplesPerMeter, terrain.SamplesPerMeter);
        EXPECT_EQ(cfg.StreamingRadius, terrain.StreamingRadius);
        EXPECT_EQ(cfg.Base.Source, source) << "the provisioned tiled terrain does not carry the authored base source";
        if (source == TerrainBaseSource::HeightmapAsset)
        {
            EXPECT_EQ(cfg.Base.Heightmap, heightmap)
                << "the provisioned tiled terrain does not hold the authored heightmap";
            EXPECT_EQ(cfg.Base.HeightmapGuid, heightmapGuid);
        }
        else
        {
            EXPECT_EQ(cfg.Base.Heightmap, nullptr);
        }
        // Provisioned and unchanged: nothing to re-provision.
        const TiledTerrainEdit edit = svc.CompareTiledTerrainConfig(cfg, terrain, std::nullopt);
        EXPECT_FALSE(edit.ResolutionChanged || edit.SizeChanged || edit.BaseChanged)
            << "a freshly provisioned terrain already differs from its component";
    }

    const Components::Terrain terrain = MakeTiledTerrainComponent(TerrainBaseSource::HeightmapAsset, heightmapGuid);
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(svc.BuildTiledTerrainConfig(terrain, "", std::nullopt));
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_EQ(tiled->Config.TilesPerAxisX, 2u);
    TerrainTests::PlaceTiledTerrainCorner(*tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);
    // The oracle comes from a base resolved by hand, not from the config under test.
    const Terrain::HeightfieldData oracle = MakeUntiledBaseOracle(MakeBaseTestTiledConfig(
        svc.ResolveTiledTerrainBase(TerrainBaseSource::HeightmapAsset, heightmapGuid)));
    for (int32 x = 0; x < 2; ++x)
    {
        const TerrainTileData* tile = svc.LoadTile(handle, TileCoord{x, 0});
        ASSERT_NE(tile, nullptr);
        ExpectTileMatchesUntiledBase(*tile, *tiled, oracle, 37, "provisioned from the component");
    }
    svc.DestroyTiledTerrain(handle);
}

// The re-provision rule extraction applies every tick. A base edit (source, asset, or a
// content event on the heightmap) re-provisions on the tick it is seen, with no settle
// debounce, also in the middle of a density drag; an unchanged component never does; a
// density edit still waits for kReprovisionSettleFrames unchanged ticks. Without the base
// arm, a base edit leaves every tile on the old base until something else re-provisions.
TEST(TerrainRegionBake, ABaseEditReprovisionsATiledTerrainAtOnce)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    const GUID otherHeightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);
    ASSERT_NE(SeedNoiseHeightmap(svc, otherHeightmapGuid), nullptr);

    const Components::Terrain authored = MakeTiledTerrainComponent(TerrainBaseSource::HeightmapAsset, heightmapGuid);
    TiledTerrainConfig live = svc.BuildTiledTerrainConfig(authored, "", std::nullopt);
    std::unordered_map<uint32, TerrainReprovisionDebounce> debounces;
    constexpr uint32 kSlot = 3;
    const auto tick = [&](const Components::Terrain& terrain,
                          std::optional<GeneratedNoiseRelief> generatedNoise = std::nullopt) {
        return StepTiledReprovision(debounces, kSlot, svc.CompareTiledTerrainConfig(live, terrain, generatedNoise),
                                    terrain.SamplesPerMeter, terrain.SizeX, terrain.SizeZ, generatedNoise,
                                    kReprovisionSettleFrames);
    };

    for (uint32 i = 0; i < 2 * kReprovisionSettleFrames + 2; ++i)
        EXPECT_FALSE(tick(authored)) << "an unchanged terrain re-provisions at tick " << i;
    EXPECT_EQ(debounces.count(kSlot), 0u) << "an unchanged terrain holds debounce state";

    struct BaseEdit
    {
        const char* Label;
        Components::Terrain Terrain;
        std::optional<GeneratedNoiseRelief> GeneratedNoise;
    };
    BaseEdit edits[] = {
        {"source to Flat", authored, std::nullopt},
        {"source to Flat under a Generated noise", authored, GeneratedNoiseRelief{Components::TerrainNoisePreset::Rolling}},
        {"another heightmap asset", authored, std::nullopt},
    };
    edits[0].Terrain.BaseSource = TerrainBaseSource::Flat;
    edits[1].Terrain.BaseSource = TerrainBaseSource::Flat;
    edits[2].Terrain.TerrainAssetGuid.Set(otherHeightmapGuid);
    for (const BaseEdit& edit : edits)
        EXPECT_TRUE(tick(edit.Terrain, edit.GeneratedNoise))
            << edit.Label << ": the base edit did not re-provision on its first tick";

    // A content event on the heightmap (any eviction, not only a hot reload) re-provisions;
    // the terrain provisioned after it is current again.
    ASSERT_TRUE(svc.EvictDecodedHeightmap(heightmapGuid));
    EXPECT_TRUE(tick(authored)) << "a heightmap eviction did not re-provision";
    svc.SeedDecodedHeightmapForTests(heightmapGuid, Terrain::HeightfieldData(33, 33, 0.25f));
    live = svc.BuildTiledTerrainConfig(authored, "", std::nullopt);
    EXPECT_FALSE(tick(authored)) << "the terrain provisioned after the eviction re-provisions again";

    // A density edit waits for the settle debounce.
    Components::Terrain denser = authored;
    denser.SamplesPerMeter = 2.0f;
    for (uint32 i = 0; i < kReprovisionSettleFrames; ++i)
        EXPECT_FALSE(tick(denser)) << "a density edit re-provisioned before it settled, tick " << i;
    EXPECT_TRUE(tick(denser)) << "a settled density edit did not re-provision";

    // A base edit in the middle of a density drag does not wait for the drag.
    debounces.clear();
    Components::Terrain dragging = denser;
    EXPECT_FALSE(tick(dragging));
    dragging.SamplesPerMeter = 1.5f;
    dragging.BaseSource = TerrainBaseSource::Flat;
    EXPECT_TRUE(tick(dragging)) << "a base edit waited for a density drag to settle";

    EXPECT_FALSE(tick(authored));
    EXPECT_EQ(debounces.count(kSlot), 0u) << "the debounce state outlived the edit";
}

// An Inspector drag of a Generated noise's Weight sets a new value on each of 30 ticks. The tiled terrain re-provisions
// once, after the last value holds for kReprovisionSettleFrames ticks, not once for each value.
TEST(TerrainRegionBake, AWeightDragOfAGeneratedNoiseReprovisionsOnceItSettles)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const Components::Terrain terrain = MakeTiledTerrainComponent(Components::TerrainBaseSource::Flat, GUID{});
    GeneratedNoiseRelief relief{Components::TerrainNoisePreset::Rolling, 1.0f};
    TiledTerrainConfig live = svc.BuildTiledTerrainConfig(terrain, "", relief);
    std::unordered_map<uint32, TerrainReprovisionDebounce> debounces;
    constexpr uint32 kSlot = 5;
    uint32 reprovisions = 0;
    const auto tick = [&]
    {
        if (!StepTiledReprovision(debounces, kSlot, svc.CompareTiledTerrainConfig(live, terrain, relief),
                                  terrain.SamplesPerMeter, terrain.SizeX, terrain.SizeZ, relief,
                                  kReprovisionSettleFrames))
            return;
        ++reprovisions;
        live = svc.BuildTiledTerrainConfig(terrain, "", relief);
    };

    constexpr uint32 kDragValues = 30;
    for (uint32 value = 1; value <= kDragValues; ++value)
    {
        relief.Weight = 1.0f + 0.02f * static_cast<float32>(value);
        tick();
    }
    EXPECT_EQ(reprovisions, 0u) << "the drag of " << kDragValues << " values re-provisioned before it settled";
    for (uint32 hold = 0; hold < kReprovisionSettleFrames; ++hold)
        tick();
    EXPECT_EQ(reprovisions, 1u) << "the settled Weight did not re-provision exactly once";
    for (uint32 hold = 0; hold < 2 * kReprovisionSettleFrames; ++hold)
        tick();
    EXPECT_EQ(reprovisions, 1u) << "the terrain provisioned at the settled Weight re-provisioned again";
    EXPECT_EQ(debounces.count(kSlot), 0u) << "the debounce state outlived the edit";
}

// A planar terrain authored below 0.01 samples per meter clamps to the minimum when created,
// compares equal to that clamped config on every tick, and still re-provisions when raised above it.
TEST(TerrainRegionBake, ATerrainBelowTheMinimumSampleDensitySettlesAfterOneProvision)
{
    ScopedTerrainService scoped;
    auto& service = TerrainService::Get();

    Components::Terrain authored{};
    authored.SizeX = 700000.0f;
    authored.SizeZ = 700000.0f;
    authored.HeightScale = 256.0f;
    authored.SamplesPerMeter = 0.005f;
    authored.BaseSource = Components::TerrainBaseSource::Flat;

    const TiledTerrainHandle handle = service.CreateTiledTerrain(service.BuildTiledTerrainConfig(authored, "", std::nullopt));
    const TiledTerrainData* tiled = service.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    EXPECT_FLOAT_EQ(tiled->Config.SamplesPerMeter, Terrain::kMinSamplesPerMeter);

    const TiledTerrainEdit initialEdit = service.CompareTiledTerrainConfig(tiled->Config, authored, std::nullopt);
    EXPECT_FALSE(initialEdit.ResolutionChanged) << "a clamped minimum density must match its provisioned config";
    EXPECT_FALSE(initialEdit.SizeChanged);
    EXPECT_FALSE(initialEdit.BaseChanged);

    std::unordered_map<uint32, TerrainReprovisionDebounce> debounces;
    constexpr uint32 kSlot = 4;
    for (uint32 tickIndex = 0; tickIndex < 2u * kReprovisionSettleFrames + 2u; ++tickIndex)
    {
        const TiledTerrainEdit edit = service.CompareTiledTerrainConfig(tiled->Config, authored, std::nullopt);
        EXPECT_FALSE(StepTiledReprovision(debounces, kSlot, edit, authored.SamplesPerMeter, authored.SizeX,
                                          authored.SizeZ, std::nullopt, kReprovisionSettleFrames))
            << "the clamped terrain re-provisioned at tick " << tickIndex;
    }
    EXPECT_EQ(debounces.count(kSlot), 0u);

    // Another value below the minimum still clamps to the same 0.01 config, so nothing rebuilds.
    for (const float32 subMinimum : {0.008f, 0.0f, -1.0f})
    {
        Components::Terrain adjusted = authored;
        adjusted.SamplesPerMeter = subMinimum;
        EXPECT_FALSE(service.CompareTiledTerrainConfig(tiled->Config, adjusted, std::nullopt).ResolutionChanged)
            << "sub-minimum density " << subMinimum << " triggered a re-provision";
    }

    // Raising the density above 0.01 reports a resolution change and settles after the debounce window.
    Components::Terrain finer = authored;
    finer.SamplesPerMeter = 0.02f;
    const TiledTerrainEdit finerEdit = service.CompareTiledTerrainConfig(tiled->Config, finer, std::nullopt);
    EXPECT_TRUE(finerEdit.ResolutionChanged);
    for (uint32 tickIndex = 0; tickIndex < kReprovisionSettleFrames; ++tickIndex)
        EXPECT_FALSE(StepTiledReprovision(debounces, kSlot, finerEdit, finer.SamplesPerMeter, finer.SizeX,
                                          finer.SizeZ, std::nullopt, kReprovisionSettleFrames));
    EXPECT_TRUE(StepTiledReprovision(debounces, kSlot, finerEdit, finer.SamplesPerMeter, finer.SizeX,
                                     finer.SizeZ, std::nullopt, kReprovisionSettleFrames));

    service.DestroyTiledTerrain(handle);
}

namespace
{
// The world transform of a terrain centered at `centerX` on the X axis.
Components::WorldTransform TerrainTransformAt(float64 centerX)
{
    Components::WorldTransform transform{};
    transform.Position.X = centerX;
    return transform;
}

// Makes the tiled terrain of `terrain`, centered at `centerX` on the X axis, as the extraction system makes it
// (BuildTiledTerrainConfig, then the corner through TiledTerrainData::SetCorner), loads every tile at full
// detail and points the component at it.
TiledTerrainData& ProvisionResidentTiledTerrain(TerrainService& svc, Components::Terrain& terrain, float64 centerX)
{
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(svc.BuildTiledTerrainConfig(terrain, "", std::nullopt));
    TiledTerrainData& tiled = *svc.GetTiledTerrainData(handle);
    tiled.SetCorner(terrain, TerrainTransformAt(centerX));
    for (uint32 z = 0; z < tiled.Config.TilesPerAxisZ; ++z)
        for (uint32 x = 0; x < tiled.Config.TilesPerAxisX; ++x)
            svc.LoadTile(handle, TileCoord{static_cast<int32>(x), static_cast<int32>(z)})->LodState =
                TileLodState::Full;
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    return tiled;
}

ECS::EntityHandle AddTiledTerrainEntity(ECS::World& world, const Components::Terrain& terrain, float64 centerX)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate<Components::Terrain>(entity, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(entity, TerrainTransformAt(centerX));
    return entity;
}

// The height version of every tile of `tiled`, in tile order.
std::vector<uint64> TileHeightVersions(const TiledTerrainData& tiled)
{
    std::vector<std::pair<TileCoord, uint64>> tiles;
    for (const auto& [coord, tile] : tiled.Tiles)
        tiles.emplace_back(coord, tile->HeightfieldVersion);
    std::sort(tiles.begin(), tiles.end(), [](const auto& a, const auto& b) {
        return a.first.Z != b.first.Z ? a.first.Z < b.first.Z : a.first.X < b.first.X;
    });
    std::vector<uint64> versions;
    for (const auto& [coord, version] : tiles)
        versions.push_back(version);
    return versions;
}

// Every tile of `actual` is baked and holds the heights of the same tile of `expected`, byte for byte.
void ExpectBakedToTheHeightsOf(const TiledTerrainData& actual, const TiledTerrainData& expected)
{
    ASSERT_EQ(actual.Tiles.size(), expected.Tiles.size());
    for (const auto& [coord, expectedTile] : expected.Tiles)
    {
        const TerrainTileData& tile = *actual.Tiles.at(coord);
        ASSERT_TRUE(tile.ModifiersApplied) << "tile (" << coord.X << "," << coord.Z << ") was not baked";
        ASSERT_EQ(tile.Heightfield().GetSampleCount(), expectedTile->Heightfield().GetSampleCount());
        EXPECT_EQ(std::memcmp(tile.Heightfield().GetRawSamples(), expectedTile->Heightfield().GetRawSamples(),
                              tile.Heightfield().GetSampleCount() * sizeof(float32)),
                  0)
            << "tile (" << coord.X << "," << coord.Z << ") differs from the same tile of the reference world";
    }
}

// A circle volume at (x, z) whose Surface Rules effect paints material slot 1 on every texel under it.
ECS::EntityHandle CreateCircleRulesVolume(ECS::World& world, float32 x, float32 z, float32 radius)
{
    const ECS::EntityHandle volume = world.CreateEntity();
    Components::TerrainModifierVolume shape{};
    shape.Shape = Components::TerrainVolumeShape::Circle;
    shape.Radius = radius;
    shape.Falloff = 8.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(volume, shape);

    Components::TerrainSurfaceRulesEffect rules{};
    rules.RuleCount = 1;
    rules.Rules[0].MaterialSlot = 1;
    rules.Rules[0].Strength = 1.0f;
    world.AddComponentImmediate<Components::TerrainSurfaceRulesEffect>(volume, rules);

    Components::WorldTransform transform{};
    transform.Position.X = x;
    transform.Position.Z = z;
    world.AddComponentImmediate<Components::WorldTransform>(volume, transform);
    return volume;
}
} // namespace

// A base edit re-provisions a tiled terrain in the frame it is seen, and the extraction system runs after the
// modifier system. So the modifier system bakes again no tile of the set that goes in that frame, and the set made
// for the new base bakes to the heights of a world that starts with that base.
TEST(TerrainRegionBake, BaseChangeBakesNoTileOfTheRetiringSetAgain)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    Components::Terrain authored = MakeTiledTerrainComponent(TerrainBaseSource::Flat, heightmapGuid);
    TiledTerrainData& retiring = ProvisionResidentTiledTerrain(svc, authored, 0.0f);
    const TiledTerrainHandle retiringHandle{authored.TiledTerrainHandle, authored.TiledTerrainGeneration};
    const ECS::EntityHandle terrainEntity = AddTiledTerrainEntity(world, authored, 0.0f);
    CreateFlattenModifier(world, 300.0f, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_TRUE(retiring.ResidentSplatsBaked) << "the first update did not bake the terrain";

    // A tile under the flatten streams in before the base edit.
    const float32 tileSize = retiring.Config.TileWorldSize;
    const auto under = std::find_if(retiring.Tiles.begin(), retiring.Tiles.end(), [&](const auto& entry) {
        const float32 x0 = TileWorldOrigin(retiring.Corner().Float32X(), entry.first.X, tileSize);
        const float32 z0 = TileWorldOrigin(retiring.Corner().Float32Z(), entry.first.Z, tileSize);
        return x0 <= 300.0f && 300.0f < x0 + tileSize && z0 <= 200.0f && 200.0f < z0 + tileSize;
    });
    ASSERT_NE(under, retiring.Tiles.end());
    TerrainTileData& arrival = *under->second;
    svc.SetTileHeightfield(retiringHandle, under->first, Terrain::HeightfieldData(arrival.Heightfield()),
                           arrival.CachedMinH, arrival.CachedMaxH);
    ASSERT_FALSE(arrival.ArrivalHeightsComposed);

    const uint64 revisionBefore = retiring.Revision;
    const std::vector<uint64> versionsBefore = TileHeightVersions(retiring);
    Components::Terrain* terrain = world.GetComponentForWrite<Components::Terrain>(terrainEntity);
    terrain->BaseSource = TerrainBaseSource::HeightmapAsset;
    ASSERT_TRUE(svc.CompareTiledTerrainConfig(retiring.Config, *terrain, std::nullopt).BaseChanged);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(retiring.Revision, revisionBefore) << "the update baked again the tile set that the base edit retires";
    EXPECT_EQ(TileHeightVersions(retiring), versionsBefore) << "a tile of the retiring set took new heights";
    EXPECT_FALSE(arrival.ArrivalHeightsComposed) << "the update baked an arrival of the set that the base edit retires";

    // The extraction system's re-provision, then the next update.
    svc.DestroyTiledTerrain(retiringHandle);
    terrain = world.GetComponentForWrite<Components::Terrain>(terrainEntity);
    const TiledTerrainData& replaced = ProvisionResidentTiledTerrain(svc, *terrain, 0.0f);
    system.Update(world, 1.0f / 60.0f);

    ECS::World freshWorld;
    RegisterModifierLifecycleEvents(freshWorld);
    Components::Terrain freshTerrain = MakeTiledTerrainComponent(TerrainBaseSource::HeightmapAsset, heightmapGuid);
    const TiledTerrainData& fresh = ProvisionResidentTiledTerrain(svc, freshTerrain, 0.0f);
    AddTiledTerrainEntity(freshWorld, freshTerrain, 0.0f);
    CreateFlattenModifier(freshWorld, 300.0f, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem freshSystem;
    freshSystem.Update(freshWorld, 1.0f / 60.0f);
    ExpectBakedToTheHeightsOf(replaced, fresh);
}

// A density edit keeps the old set until it settles, and that set bakes again none of its baked tiles meanwhile.
// When the edit is undone before it settles, the set stays, and its next bake takes the modifier edits it missed.
TEST(TerrainRegionBake, ASetKeptAfterAnUndoneDensityEditBakesTheEditsItMissed)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    Components::Terrain authored = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    const TiledTerrainData& kept = ProvisionResidentTiledTerrain(svc, authored, 0.0f);
    const ECS::EntityHandle terrainEntity = AddTiledTerrainEntity(world, authored, 0.0f);
    const ECS::EntityHandle flatten = CreateFlattenModifier(world, 300.0f, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    // One frame: a density edit, and the flatten moves.
    constexpr float32 kMovedX = -300.0f;
    world.GetComponentForWrite<Components::Terrain>(terrainEntity)->SamplesPerMeter = 2.0f;
    world.GetComponentForWrite<Components::WorldTransform>(flatten)->Position.X = kMovedX;
    const uint64 revisionBefore = kept.Revision;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(kept.Revision, revisionBefore) << "the update baked again the set that the density edit retires";

    world.GetComponentForWrite<Components::Terrain>(terrainEntity)->SamplesPerMeter = authored.SamplesPerMeter;
    system.Update(world, 1.0f / 60.0f);

    ECS::World freshWorld;
    RegisterModifierLifecycleEvents(freshWorld);
    Components::Terrain freshTerrain = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    const TiledTerrainData& fresh = ProvisionResidentTiledTerrain(svc, freshTerrain, 0.0f);
    AddTiledTerrainEntity(freshWorld, freshTerrain, 0.0f);
    CreateFlattenModifier(freshWorld, kMovedX, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem freshSystem;
    freshSystem.Update(freshWorld, 1.0f / 60.0f);
    ExpectBakedToTheHeightsOf(kept, fresh);
}

// Issue 2611. A tiled terrain moves and keeps its tiles. The modifier system runs before the extraction system, so the
// bake in the frame of the move must place every tile from the corner of the new transform: the heights, the splatmaps
// and the page overlay equal those of a terrain made at the new place.
TEST(TerrainRegionBake, AMovedTiledTerrainBakesAsOneMadeAtItsNewPlace)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);
    constexpr float32 kMovedCenterX = 250.0f;
    // On the border of the moved terrain's two tiles, so the splat lattices of both tiles hold the circle.
    constexpr float32 kRulesX = kMovedCenterX;
    constexpr float32 kRulesZ = -150.0f;
    constexpr float32 kRulesRadius = 80.0f;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    Components::Terrain authored = MakeTiledTerrainComponent(TerrainBaseSource::HeightmapAsset, heightmapGuid);
    TiledTerrainData& moved = ProvisionResidentTiledTerrain(svc, authored, 0.0f);
    moved.PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    const ECS::EntityHandle terrainEntity = AddTiledTerrainEntity(world, authored, 0.0f);
    CreateFlattenModifier(world, 300.0f, 200.0f, 12.0f, 60.0f);
    CreateCircleRulesVolume(world, kRulesX, kRulesZ, kRulesRadius);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_TRUE(moved.ResidentSplatsBaked) << "the first update did not bake the terrain";

    // The frame of the move and the frame after it. Only the entity's position changes: the test writes no corner.
    world.GetComponentForWrite<Components::WorldTransform>(terrainEntity)->Position.X = kMovedCenterX;
    system.Update(world, 1.0f / 60.0f);
    system.Update(world, 1.0f / 60.0f);

    ECS::World freshWorld;
    RegisterModifierLifecycleEvents(freshWorld);
    Components::Terrain freshTerrain = MakeTiledTerrainComponent(TerrainBaseSource::HeightmapAsset, heightmapGuid);
    TiledTerrainData& fresh = ProvisionResidentTiledTerrain(svc, freshTerrain, kMovedCenterX);
    fresh.PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    AddTiledTerrainEntity(freshWorld, freshTerrain, kMovedCenterX);
    CreateFlattenModifier(freshWorld, 300.0f, 200.0f, 12.0f, 60.0f);
    CreateCircleRulesVolume(freshWorld, kRulesX, kRulesZ, kRulesRadius);
    TerrainModifierSystem freshSystem;
    freshSystem.Update(freshWorld, 1.0f / 60.0f);
    ExpectBakedToTheHeightsOf(moved, fresh);

    // The splatmaps, with a positive control: two unpainted splatmaps are equal for the trivial reason.
    std::size_t paintedTexels = 0;
    for (const auto& [coord, expectedTile] : fresh.Tiles)
    {
        const TerrainTileData& tile = *moved.Tiles.at(coord);
        paintedTexels += WeightedTexelCount(expectedTile->Splatmap);
        ASSERT_EQ(tile.Splatmap.size(), expectedTile->Splatmap.size());
        EXPECT_EQ(std::memcmp(tile.Splatmap.data(), expectedTile->Splatmap.data(), tile.Splatmap.size()), 0)
            << "the splatmap of tile (" << coord.X << "," << coord.Z << ") differs from the reference world";
    }
    EXPECT_GT(paintedTexels, 0u) << "the rules volume painted no texel of the reference world";

    // Over both overlays' extents: a sample that one overlay holds and the other does not differs too.
    ASSERT_NE(moved.PageOverlay, nullptr) << "the moved terrain holds no page overlay";
    ASSERT_NE(fresh.PageOverlay, nullptr);
    ASSERT_TRUE(moved.PageOverlay->Extent(0).has_value());
    ASSERT_TRUE(fresh.PageOverlay->Extent(0).has_value());
    const PageStreaming::PageSampleRect rect =
        PageStreaming::Union(*moved.PageOverlay->Extent(0), *fresh.PageOverlay->Extent(0));
    uint32 mismatches = 0;
    for (uint32 z = rect.MinZ; z < rect.MinZ + rect.Height(); ++z)
        for (uint32 x = rect.MinX; x < rect.MinX + rect.Width(); ++x)
        {
            const float32 actual = LayerDelta(*moved.PageOverlay, 0, x, z);
            const float32 expected = LayerDelta(*fresh.PageOverlay, 0, x, z);
            mismatches += std::memcmp(&actual, &expected, sizeof(float32)) != 0 ? 1u : 0u;
        }
    EXPECT_EQ(mismatches, 0u) << "overlay deltas of the moved terrain that differ from a terrain made at its place";
}

// A Height Scale edit on a heightmap or flat terrain re-bakes that terrain whole (no re-provision) and no other.
TEST(TerrainRegionBake, HeightScaleEditOnOneTerrainBakesOnlyIt)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    constexpr float32 kOtherCenterX = 4096.0f;
    Components::Terrain edited = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    Components::Terrain other = edited;
    TiledTerrainData& editedTiled = ProvisionResidentTiledTerrain(svc, edited, 0.0f);
    TiledTerrainData& otherTiled = ProvisionResidentTiledTerrain(svc, other, kOtherCenterX);
    const ECS::EntityHandle editedEntity = AddTiledTerrainEntity(world, edited, 0.0f);
    AddTiledTerrainEntity(world, other, kOtherCenterX);
    CreateFlattenModifier(world, 300.0f, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_TRUE(editedTiled.ResidentSplatsBaked && otherTiled.ResidentSplatsBaked)
        << "the first update did not bake both terrains";

    const uint64 editedRevision = editedTiled.Revision;
    const uint64 otherRevision = otherTiled.Revision;
    const std::vector<uint64> otherVersions = TileHeightVersions(otherTiled);
    world.GetComponentForWrite<Components::Terrain>(editedEntity)->HeightScale = 1.5f * kTiledHeightScale;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_GT(editedTiled.Revision, editedRevision) << "the terrain whose Height Scale changed was not baked";
    EXPECT_EQ(otherTiled.Revision, otherRevision) << "the Height Scale edit of one terrain baked another";
    EXPECT_EQ(TileHeightVersions(otherTiled), otherVersions) << "a tile of the other terrain took new heights";
}

// A tiled terrain carries the stack of the last gather and its keys: a modifier move gathers again, and the terrain
// then carries the new stack under that gather's count, with its own state key unchanged.
TEST(TerrainRegionBake, ATiledTerrainCarriesTheLastGathersStack)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    Components::Terrain authored = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    const TiledTerrainData& tiled = ProvisionResidentTiledTerrain(svc, authored, 0.0f);
    AddTiledTerrainEntity(world, authored, 0.0f);
    const ECS::EntityHandle flatten = CreateFlattenModifier(world, 300.0f, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    ModifierBakeInputs gathered;
    TerrainModifierSystemTestAccess::FillBakeInputsWithTheStack(system, gathered);
    ASSERT_NE(tiled.GatheredModifierStack, nullptr) << "the update put no stack on the tiled terrain";
    EXPECT_EQ(tiled.GatheredModifierStack, gathered.Stack) << "the terrain carries a stack that is not the last gather's";
    EXPECT_EQ(tiled.GatheredModifierKeys.StackGeneration, TerrainModifierSystem::GetGatherCount());
    EXPECT_EQ(tiled.GatheredModifierKeys.WorldGeneration, world.GetLifecycleResetGeneration());
    EXPECT_NE(tiled.GatheredModifierKeys.TerrainStateHash, 0u);

    const ModifierBakeKeys before = tiled.GatheredModifierKeys;
    world.GetComponentForWrite<Components::WorldTransform>(flatten)->Position.X = -300.0f;
    system.Update(world, 1.0f / 60.0f);
    ModifierBakeInputs regathered;
    TerrainModifierSystemTestAccess::FillBakeInputsWithTheStack(system, regathered);
    ASSERT_NE(regathered.Stack, gathered.Stack) << "the modifier move did not gather again";
    EXPECT_EQ(tiled.GatheredModifierStack, regathered.Stack) << "the terrain kept the stack of an older gather";
    EXPECT_EQ(tiled.GatheredModifierKeys.StackGeneration, TerrainModifierSystem::GetGatherCount());
    EXPECT_GT(tiled.GatheredModifierKeys.StackGeneration, before.StackGeneration);
    EXPECT_EQ(tiled.GatheredModifierKeys.TerrainStateHash, before.TerrainStateHash)
        << "a modifier move changed the terrain's own state key";
}

namespace
{
// A 1024 m terrain centered at X 522.3, which is not a 32-bit value: its exact corner is 10.3 m (in double); its
// 32-bit center, 522.29998779296875, minus 512 is 10.29998779296875; and the exact corner rounded to 32 bits is
// 10.300000190734863.
constexpr float64 kNearOriginCenterX = 522.3;
constexpr float32 kNearOriginSize = 1024.0f;

// The 32-bit corner of a terrain of size `size` centered at `centerX` as the 32-bit frame computes it: the 32-bit
// center minus half the size, in 32 bits.
float32 CornerOfThe32BitCenter(float64 centerX, float32 size)
{
    return static_cast<float32>(centerX) - 0.5f * size;
}

// What the 32-bit readers, the double readers and the keys of one terrain read.
struct CornerReadings
{
    float32 Corner32X = 0.0f;       // TiledTerrainData::Corner
    float32 PlacementX = 0.0f;      // the compose's copy (GetPlacement)
    float32 FootprintX = 0.0f;      // the query's 32-bit footprint (Footprint: the change rectangles)
    float64 ExactX = 0.0;           // TiledTerrainData::Corner
    float64 QueryExactX = 0.0;      // the height query (SurfaceHeightQuery::FootprintOriginX)
    uint64 SplatStoreKey = 0;
    uint64 StateHash = 0;
};

// The readings of the near-origin terrain centered at `centerX`, provisioned in a new service and baked once by a
// new modifier system, so that two readings differ only by the center.
CornerReadings ReadNearOriginTerrain(float64 centerX)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    Components::Terrain terrain = MakeTiledTerrainComponent(Components::TerrainBaseSource::Flat, GUID{});
    terrain.SizeX = terrain.SizeZ = kNearOriginSize;
    const TiledTerrainData& tiled = ProvisionResidentTiledTerrain(svc, terrain, centerX);
    AddTiledTerrainEntity(world, terrain, centerX);
    CreateFlattenModifier(world, 300.0f, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    CornerReadings readings;
    readings.Corner32X = tiled.Corner().Float32X();
    readings.PlacementX = tiled.GetPlacement().WorldOriginX;
    const SurfaceHeightQuery query = svc.SurfaceQuery(terrain, TerrainTransformAt(centerX));
    EXPECT_TRUE(query.IsValid());
    readings.FootprintX = query.Footprint().X;
    readings.ExactX = tiled.Corner().ExactX();
    readings.QueryExactX = query.FootprintOriginX();
    readings.SplatStoreKey = system.SurfaceStoreKey(tiled, PageStreaming::PageFieldKind::Splat, 0u,
                                                    tiled.Config.HeightScale, 0.0f,
                                                    TerrainColorGroundWrite{});
    readings.StateHash = tiled.GatheredModifierKeys.TerrainStateHash;
    return readings;
}
} // namespace

// Near the origin, a terrain whose center is not a 32-bit value: every 32-bit reader takes the corner of its 32-bit
// center (the stored corner, the compose, the query's 32-bit footprint); the double readers take the exact corner.
TEST(TerrainRegionBake, The32BitReadersOfATerrainNearTheOriginTakeTheCornerOfIts32BitCenter)
{
    const float32 expected = CornerOfThe32BitCenter(kNearOriginCenterX, kNearOriginSize);
    const float64 exact = kNearOriginCenterX - 0.5 * static_cast<float64>(kNearOriginSize);
    ASSERT_NE(static_cast<float32>(exact), expected) << "the layout does not tell the two roundings apart";
    const CornerReadings readings = ReadNearOriginTerrain(kNearOriginCenterX);
    EXPECT_EQ(readings.Corner32X, expected) << "the stored 32-bit corner is not the corner of the 32-bit center";
    EXPECT_EQ(readings.PlacementX, expected) << "the compose takes another 32-bit corner";
    EXPECT_EQ(readings.FootprintX, expected) << "the query's 32-bit footprint takes another corner";
    EXPECT_EQ(readings.ExactX, exact) << "the stored exact corner is not the exact corner";
    EXPECT_EQ(readings.QueryExactX, exact) << "the height query does not read the exact corner";
}

// The store key and the state hash of that terrain are those of the same terrain at its 32-bit center, the only
// center the 32-bit frame sees: no store is cooked again and no full bake runs for the exact corner.
TEST(TerrainRegionBake, TheStoreKeyAndTheStateHashOfATerrainNearTheOriginAreThoseOfIts32BitCenter)
{
    const float64 center32 = static_cast<float64>(static_cast<float32>(kNearOriginCenterX));
    ASSERT_NE(center32, kNearOriginCenterX);
    const CornerReadings exact = ReadNearOriginTerrain(kNearOriginCenterX);
    const CornerReadings at32BitCenter = ReadNearOriginTerrain(center32);
    ASSERT_NE(exact.SplatStoreKey, 0u);
    ASSERT_NE(exact.StateHash, 0u);
    EXPECT_EQ(exact.SplatStoreKey, at32BitCenter.SplatStoreKey) << "the store key reads another corner";
    EXPECT_EQ(exact.StateHash, at32BitCenter.StateHash) << "the state hash reads another center";
}

// Two placements of that terrain less than one 32-bit step of its center apart have the same state hash and every
// 32-bit corner: a move that small moves no 32-bit reader while the hash keeps the bake, so no half-moved state.
TEST(TerrainRegionBake, AMoveSmallerThanA32BitStepOfTheCenterKeepsTheStateHashAndEvery32BitCorner)
{
    constexpr float64 kMovedCenterX = kNearOriginCenterX + 1.0e-5;
    ASSERT_EQ(static_cast<float32>(kMovedCenterX), static_cast<float32>(kNearOriginCenterX))
        << "the move is not smaller than a 32-bit step of the center";
    const CornerReadings before = ReadNearOriginTerrain(kNearOriginCenterX);
    const CornerReadings after = ReadNearOriginTerrain(kMovedCenterX);
    EXPECT_EQ(after.StateHash, before.StateHash);
    EXPECT_EQ(after.SplatStoreKey, before.SplatStoreKey) << "the store key moved";
    EXPECT_EQ(after.Corner32X, before.Corner32X) << "the stored 32-bit corner moved";
    EXPECT_EQ(after.PlacementX, before.PlacementX) << "the compose's corner moved";
    EXPECT_EQ(after.FootprintX, before.FootprintX) << "the query's 32-bit footprint moved";
    EXPECT_NE(after.ExactX, before.ExactX) << "the exact corner did not take the move";
}

// A Height Scale edit of one terrain moves that terrain's own state key and nothing else: not its stack, not its
// other keys, and nothing the other terrain carries.
TEST(TerrainRegionBake, AHeightScaleEditMovesOnlyThatTerrainsStateKey)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    constexpr float32 kOtherCenterX = 4096.0f;
    Components::Terrain edited = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    Components::Terrain other = edited;
    const TiledTerrainData& editedTiled = ProvisionResidentTiledTerrain(svc, edited, 0.0f);
    const TiledTerrainData& otherTiled = ProvisionResidentTiledTerrain(svc, other, kOtherCenterX);
    const ECS::EntityHandle editedEntity = AddTiledTerrainEntity(world, edited, 0.0f);
    AddTiledTerrainEntity(world, other, kOtherCenterX);
    CreateFlattenModifier(world, 300.0f, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_TRUE(editedTiled.GatheredModifierStack && otherTiled.GatheredModifierStack)
        << "the first update put no stack on the terrains";

    const ModifierBakeKeys editedBefore = editedTiled.GatheredModifierKeys;
    const ModifierBakeKeys otherBefore = otherTiled.GatheredModifierKeys;
    const std::shared_ptr<const ModifierStack> stackBefore = editedTiled.GatheredModifierStack;
    world.GetComponentForWrite<Components::Terrain>(editedEntity)->HeightScale = 1.5f * kTiledHeightScale;
    system.Update(world, 1.0f / 60.0f);

    EXPECT_NE(editedTiled.GatheredModifierKeys.TerrainStateHash, editedBefore.TerrainStateHash)
        << "the Height Scale edit did not move the terrain's own state key";
    ModifierBakeKeys editedOtherKeys = editedTiled.GatheredModifierKeys;
    editedOtherKeys.TerrainStateHash = editedBefore.TerrainStateHash;
    EXPECT_EQ(editedOtherKeys, editedBefore) << "the Height Scale edit moved a key other than the state key";
    EXPECT_EQ(editedTiled.GatheredModifierStack, stackBefore) << "the Height Scale edit replaced the stack";
    EXPECT_EQ(otherTiled.GatheredModifierKeys, otherBefore) << "the edit of one terrain moved a key of another";
    EXPECT_EQ(otherTiled.GatheredModifierStack, stackBefore);
}

// The bake reads no layer table (the render material reads it), so a layer-table edit moves no key and gathers
// nothing.
TEST(TerrainRegionBake, ALayerTableEditMovesNoKey)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    Components::Terrain authored = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    const TiledTerrainData& tiled = ProvisionResidentTiledTerrain(svc, authored, 0.0f);
    const ECS::EntityHandle terrainEntity = AddTiledTerrainEntity(world, authored, 0.0f);
    CreateFlattenModifier(world, 300.0f, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(tiled.GatheredModifierStack, nullptr) << "the update put no stack on the tiled terrain";

    const ModifierBakeKeys keysBefore = tiled.GatheredModifierKeys;
    const std::shared_ptr<const ModifierStack> stackBefore = tiled.GatheredModifierStack;
    const uint64 gathersBefore = TerrainModifierSystem::GetGatherCount();
    Components::Terrain* terrain = world.GetComponentForWrite<Components::Terrain>(terrainEntity);
    terrain->MaterialLibraryGuid.Set(GUID("1f2e3d4c-5b6a-4798-8877-665544332211"));
    terrain->LayerAlbedoTexture[0].Set(GUID("2a3b4c5d-6e7f-4801-9233-445566778899"));
    system.Update(world, 1.0f / 60.0f);

    EXPECT_EQ(tiled.GatheredModifierKeys, keysBefore) << "a layer-table edit moved a key of the terrain's bake";
    EXPECT_EQ(tiled.GatheredModifierStack, stackBefore) << "a layer-table edit replaced the stack";
    EXPECT_EQ(TerrainModifierSystem::GetGatherCount(), gathersBefore) << "a layer-table edit gathered the modifiers";
}

// Marks every tile of `tiled` as baked, so that the next update owes it no bake.
void MarkEveryTileBaked(TiledTerrainData& tiled)
{
    for (auto& [coord, tile] : tiled.Tiles)
    {
        tile->ModifiersApplied = true;
        tile->CoarseSplatBaked = true;
    }
}

// With no modifier no bake runs, and each tiled terrain still carries the stack of the last gather (empty) and its
// own keys. A Height Scale edit moves the state key of the edited terrain and nothing that the other terrain carries.
TEST(TerrainRegionBake, WithNoModifierEachTiledTerrainCarriesAnEmptyStackAndItsOwnKeys)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    constexpr float32 kOtherCenterX = 4096.0f;
    Components::Terrain edited = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    Components::Terrain other = edited;
    TiledTerrainData& editedTiled = ProvisionResidentTiledTerrain(svc, edited, 0.0f);
    TiledTerrainData& otherTiled = ProvisionResidentTiledTerrain(svc, other, kOtherCenterX);
    MarkEveryTileBaked(editedTiled);
    MarkEveryTileBaked(otherTiled);
    const ECS::EntityHandle editedEntity = AddTiledTerrainEntity(world, edited, 0.0f);
    AddTiledTerrainEntity(world, other, kOtherCenterX);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    ASSERT_NE(editedTiled.GatheredModifierStack, nullptr) << "with no modifier the update put no stack on the terrain";
    EXPECT_TRUE(editedTiled.GatheredModifierStack->AppliedModifiers.empty());
    EXPECT_EQ(otherTiled.GatheredModifierStack, editedTiled.GatheredModifierStack);
    EXPECT_EQ(editedTiled.GatheredModifierKeys.StackGeneration, TerrainModifierSystem::GetGatherCount());
    EXPECT_EQ(editedTiled.GatheredModifierKeys.WorldGeneration, world.GetLifecycleResetGeneration());
    EXPECT_NE(editedTiled.GatheredModifierKeys.TerrainStateHash, otherTiled.GatheredModifierKeys.TerrainStateHash)
        << "two terrains at different places carry one state key";

    const ModifierBakeKeys editedBefore = editedTiled.GatheredModifierKeys;
    const ModifierBakeKeys otherBefore = otherTiled.GatheredModifierKeys;
    world.GetComponentForWrite<Components::Terrain>(editedEntity)->HeightScale = 1.5f * kTiledHeightScale;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_NE(editedTiled.GatheredModifierKeys.TerrainStateHash, editedBefore.TerrainStateHash)
        << "with no modifier the Height Scale edit did not move the terrain's own state key";
    EXPECT_EQ(otherTiled.GatheredModifierKeys, otherBefore) << "the edit of one terrain moved a key of another";
}

// A tiled terrain made after the publish, and a terrain whose tile set the extraction system replaced, carry the
// stack and their keys after the next update, also when no bake runs.
TEST(TerrainRegionBake, ATileSetMadeAfterThePublishCarriesItsKeysAfterTheNextUpdate)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    Components::Terrain first = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    MarkEveryTileBaked(ProvisionResidentTiledTerrain(svc, first, 0.0f));
    AddTiledTerrainEntity(world, first, 0.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    constexpr float32 kLaterCenterX = 4096.0f;
    Components::Terrain later = first;
    TiledTerrainData& laterTiled = ProvisionResidentTiledTerrain(svc, later, kLaterCenterX);
    MarkEveryTileBaked(laterTiled);
    const ECS::EntityHandle laterEntity = AddTiledTerrainEntity(world, later, kLaterCenterX);
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(laterTiled.GatheredModifierStack, nullptr) << "a terrain made after the publish carries no stack";
    EXPECT_EQ(laterTiled.GatheredModifierKeys.StackGeneration, TerrainModifierSystem::GetGatherCount());
    EXPECT_EQ(laterTiled.GatheredModifierKeys.WorldGeneration, world.GetLifecycleResetGeneration());
    const ModifierBakeKeys laterKeys = laterTiled.GatheredModifierKeys;

    // The extraction system's re-provision: a new set for the same entity.
    svc.DestroyTiledTerrain(TiledTerrainHandle{later.TiledTerrainHandle, later.TiledTerrainGeneration});
    Components::Terrain* reprovisioned = world.GetComponentForWrite<Components::Terrain>(laterEntity);
    TiledTerrainData& replaced = ProvisionResidentTiledTerrain(svc, *reprovisioned, kLaterCenterX);
    MarkEveryTileBaked(replaced);
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(replaced.GatheredModifierStack, nullptr) << "the set made by a re-provision carries no stack";
    EXPECT_NE(replaced.GatheredModifierKeys.TerrainStateHash, laterKeys.TerrainStateHash)
        << "the new set carries the state key of the set it replaced";
}

// A world reset (a scene switch) moves the world key: a terrain added after the reset carries the new world's key,
// which is not zero.
TEST(TerrainRegionBake, ATerrainAddedAfterAWorldResetCarriesTheNewWorldKey)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    Components::Terrain first = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    MarkEveryTileBaked(ProvisionResidentTiledTerrain(svc, first, 0.0f));
    AddTiledTerrainEntity(world, first, 0.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    world.Clear();
    svc.DestroyTiledTerrain(TiledTerrainHandle{first.TiledTerrainHandle, first.TiledTerrainGeneration});
    Components::Terrain again = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    TiledTerrainData& againTiled = ProvisionResidentTiledTerrain(svc, again, 0.0f);
    MarkEveryTileBaked(againTiled);
    AddTiledTerrainEntity(world, again, 0.0f);
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(againTiled.GatheredModifierStack, nullptr) << "the terrain added after the reset carries no stack";
    ASSERT_NE(world.GetLifecycleResetGeneration(), 0u) << "World::Clear did not move the world's reset generation";
    EXPECT_EQ(againTiled.GatheredModifierKeys.WorldGeneration, world.GetLifecycleResetGeneration())
        << "the terrain carries another world's key";
}

// A density edit retires the set on screen until a new set replaces it. The retiring set carries the state key of
// the edited terrain, so a result made before the edit is not current for it; the new set carries another state key,
// so a result made for the retiring set is not current for the new set.
TEST(TerrainRegionBake, AResultForARetiringSetIsNotCurrentForTheSetThatReplacesIt)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    Components::Terrain authored = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    const TiledTerrainData& retiring = ProvisionResidentTiledTerrain(svc, authored, 0.0f);
    const ECS::EntityHandle terrainEntity = AddTiledTerrainEntity(world, authored, 0.0f);
    CreateFlattenModifier(world, 300.0f, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    const ModifierBakeKeys beforeEdit = retiring.GatheredModifierKeys;

    world.GetComponentForWrite<Components::Terrain>(terrainEntity)->SamplesPerMeter = 2.0f;
    system.Update(world, 1.0f / 60.0f);
    const ModifierBakeKeys retiringKeys = retiring.GatheredModifierKeys;
    EXPECT_NE(retiringKeys.TerrainStateHash, beforeEdit.TerrainStateHash)
        << "the retiring set carries the state key of the density it was made for";

    // The extraction system's replacement once the edit settles: a new set at the new density.
    svc.DestroyTiledTerrain(TiledTerrainHandle{authored.TiledTerrainHandle, authored.TiledTerrainGeneration});
    Components::Terrain* edited = world.GetComponentForWrite<Components::Terrain>(terrainEntity);
    const TiledTerrainData& replacement = ProvisionResidentTiledTerrain(svc, *edited, 0.0f);
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(replacement.GatheredModifierStack, nullptr) << "the set made for the density edit carries no stack";
    EXPECT_NE(replacement.GatheredModifierKeys.TerrainStateHash, retiringKeys.TerrainStateHash)
        << "the new set carries the state key of the retiring set, so a result made for it would pass as current";
}

// A job's copy of a published stack outlives the terrain service, the modifier system and the world, and still
// reads the stack it took. An update with no terrain service publishes nothing.
TEST(TerrainRegionBake, AStackAJobHoldsOutlivesTheTerrainServiceTheSystemAndTheWorld)
{
    using Components::TerrainBaseSource;
    std::shared_ptr<const ModifierStack> held;
    size_t heldModifiers = 0;
    {
        ECS::World world;
        RegisterModifierLifecycleEvents(world);
        auto system = std::make_unique<TerrainModifierSystem>();
        {
            ScopedTerrainService scoped;
            Components::Terrain authored = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
            const TiledTerrainData& tiled = ProvisionResidentTiledTerrain(TerrainService::Get(), authored, 0.0f);
            AddTiledTerrainEntity(world, authored, 0.0f);
            CreateFlattenModifier(world, 300.0f, 200.0f, 12.0f, 60.0f);
            system->Update(world, 1.0f / 60.0f);
            held = tiled.GatheredModifierStack;
            ASSERT_NE(held, nullptr) << "the update put no stack on the tiled terrain";
            heldModifiers = held->AppliedModifiers.size();
        }
        // The service is gone with its sets, and the terrain entity still names its set.
        system->Update(world, 1.0f / 60.0f);
        system.reset();
    }
    EXPECT_EQ(held.use_count(), 1) << "something other than the job still holds the stack";
    EXPECT_GT(heldModifiers, 0u);
    EXPECT_EQ(held->AppliedModifiers.size(), heldModifiers);
}

// The set made for a density edit is on screen until the extraction system replaces it. When the density moves
// again before its first bake, the set still bakes, to the heights of a world that starts with its density.
TEST(TerrainRegionBake, ASetMadeForADensityEditAndEditedAgainBeforeItsFirstBakeStillBakes)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    Components::Terrain authored = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    const TiledTerrainData& first = ProvisionResidentTiledTerrain(svc, authored, 0.0f);
    const TiledTerrainHandle firstHandle{authored.TiledTerrainHandle, authored.TiledTerrainGeneration};
    const ECS::EntityHandle terrainEntity = AddTiledTerrainEntity(world, authored, 0.0f);
    CreateFlattenModifier(world, 300.0f, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_TRUE(first.ResidentSplatsBaked) << "the first update did not bake the terrain";

    // The density edit, then the extraction system's re-provision once it settles.
    constexpr float32 kEditedSamplesPerMeter = 2.0f;
    world.GetComponentForWrite<Components::Terrain>(terrainEntity)->SamplesPerMeter = kEditedSamplesPerMeter;
    system.Update(world, 1.0f / 60.0f);
    svc.DestroyTiledTerrain(firstHandle);
    Components::Terrain* terrain = world.GetComponentForWrite<Components::Terrain>(terrainEntity);
    const TiledTerrainData& made = ProvisionResidentTiledTerrain(svc, *terrain, 0.0f);

    const uint64 revisionBefore = made.Revision;
    world.GetComponentForWrite<Components::Terrain>(terrainEntity)->SamplesPerMeter = 3.0f;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_GT(made.Revision, revisionBefore) << "the set made for an edit, which is on screen, was not baked";

    ECS::World freshWorld;
    RegisterModifierLifecycleEvents(freshWorld);
    Components::Terrain freshTerrain = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    freshTerrain.SamplesPerMeter = kEditedSamplesPerMeter;
    const TiledTerrainData& fresh = ProvisionResidentTiledTerrain(svc, freshTerrain, 0.0f);
    AddTiledTerrainEntity(freshWorld, freshTerrain, 0.0f);
    CreateFlattenModifier(freshWorld, 300.0f, 200.0f, 12.0f, 60.0f);
    TerrainModifierSystem freshSystem;
    freshSystem.Update(freshWorld, 1.0f / 60.0f);
    ExpectBakedToTheHeightsOf(made, fresh);
}

// A density edit keeps the old set on screen until it settles. A tile that streams into that set meanwhile takes
// its modifiers in the next update.
TEST(TerrainRegionBake, ATileThatStreamsIntoARetiringSetTakesItsModifiers)
{
    using Components::TerrainBaseSource;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    Components::Terrain authored = MakeTiledTerrainComponent(TerrainBaseSource::Flat, GUID{});
    TiledTerrainData& retiring = ProvisionResidentTiledTerrain(svc, authored, 0.0f);
    const TiledTerrainHandle handle{authored.TiledTerrainHandle, authored.TiledTerrainGeneration};
    const ECS::EntityHandle terrainEntity = AddTiledTerrainEntity(world, authored, 0.0f);
    constexpr float32 kFlattenX = 300.0f;
    constexpr float32 kFlattenZ = 200.0f;
    CreateFlattenModifier(world, kFlattenX, kFlattenZ, 12.0f, 60.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    world.GetComponentForWrite<Components::Terrain>(terrainEntity)->SamplesPerMeter = 2.0f;
    system.Update(world, 1.0f / 60.0f);

    // The streaming manager's arrival, under the flatten: new full-detail heights, no modifiers.
    const float32 tileSize = retiring.Config.TileWorldSize;
    const auto under = std::find_if(retiring.Tiles.begin(), retiring.Tiles.end(), [&](const auto& entry) {
        const float32 x0 = TileWorldOrigin(retiring.Corner().Float32X(), entry.first.X, tileSize);
        const float32 z0 = TileWorldOrigin(retiring.Corner().Float32Z(), entry.first.Z, tileSize);
        return x0 <= kFlattenX && kFlattenX < x0 + tileSize && z0 <= kFlattenZ && kFlattenZ < z0 + tileSize;
    });
    ASSERT_NE(under, retiring.Tiles.end());
    TerrainTileData& tile = *under->second;
    svc.SetTileHeightfield(handle, under->first, Terrain::HeightfieldData(tile.Heightfield()), tile.CachedMinH,
                           tile.CachedMaxH);
    ASSERT_FALSE(tile.ArrivalHeightsComposed);

    // The arrival's heights compose in its first bake frame; its splat runs a bounded number of rows a frame.
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(tile.ArrivalHeightsComposed) << "a tile that streamed into the set on screen took no modifiers";
    for (uint32 frame = 0; frame < tile.SplatmapHeight && !tile.ModifiersApplied; ++frame)
        system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(tile.ModifiersApplied) << "the arrival's bake did not finish while its set was on screen";
}

// The resident-window atlas's out-of-window coarse field: a texel no streamed tile covers
// takes the coarse base field, and BuildCoarseHeightField maps texels over the tile grid's
// extent. The grid overhangs a 1500 x 1100 m footprint (2 x 2 tiles of 1024 m), so the base
// field must span the grid too, or a heightmap terrain's out-of-window relief lands at the
// wrong place. The oracle is the same coarse field built from the resident tiles, which
// LoadTile fills from the base: where a tile has not streamed, the field must show what it
// will show once it has.
TEST(TerrainRegionBake, TheAtlasCoarseBaseFieldLinesUpWithTheTiles)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);

    TiledTerrainConfig cfg = MakeBaseTestTiledConfig(
        svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, heightmapGuid));
    cfg.WorldSizeX = 1500.0f;
    cfg.WorldSizeZ = 1100.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_EQ(tiled->Config.TilesPerAxisX, 2u);
    ASSERT_EQ(tiled->Config.TilesPerAxisZ, 2u);
    TerrainTests::PlaceTiledTerrainCorner(*tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);
    for (int32 tz = 0; tz < 2; ++tz)
        for (int32 tx = 0; tx < 2; ++tx)
            ASSERT_NE(svc.LoadTile(handle, TileCoord{tx, tz}), nullptr);

    // 65 texels a side: every texel sits on a whole metre of the tiles' 1 m lattice.
    constexpr uint32 kDim = 65;
    constexpr float32 kFallback = 0.5f;
    std::vector<float32> fromTiles;
    BuildCoarseHeightField(
        kDim, 2, 2, kFallback,
        [tiled](int32 tx, int32 tz) -> CoarseTileSource {
            const auto& hf = tiled->Tiles.at(TileCoord{tx, tz})->Heightfield();
            return {hf.GetRawSamples(), hf.GetWidth(), hf.GetHeight()};
        },
        fromTiles);

    Terrain::HeightfieldData baseField(kDim, kDim, kFallback);
    FillAtlasCoarseBaseField(baseField, *tiled);
    std::vector<float32> fromBase;
    BuildCoarseHeightField(
        kDim, 2, 2, kFallback, [](int32, int32) -> CoarseTileSource { return {}; }, fromBase,
        baseField.GetRawSamples());

    ASSERT_EQ(fromTiles.size(), static_cast<size_t>(kDim) * kDim);
    ASSERT_EQ(fromBase.size(), fromTiles.size());
    uint32 mismatched = 0;
    float32 lo = 1e30f, hi = -1e30f;
    for (size_t i = 0; i < fromTiles.size(); ++i)
    {
        if (std::abs(fromBase[i] - fromTiles[i]) > 1.0e-5f)
            ++mismatched;
        lo = std::min(lo, fromTiles[i]);
        hi = std::max(hi, fromTiles[i]);
    }
    EXPECT_EQ(mismatched, 0u) << "of " << fromTiles.size()
                              << " coarse texels, these do not show the base the resident tiles start from";
    EXPECT_GT(hi - lo, 0.1f) << "the tiles carry no relief, so the comparison proves nothing";
    svc.DestroyTiledTerrain(handle);
}

namespace
{

// The heights of `level` over SurfaceHeightRect of the Bc5 page `address`, each from the generated
// page that owns the sample.
SurfaceHeightWindow GeneratedLevelHeightWindow(const PageStreaming::GeneratedHeightPageProvider& provider,
                                               const PageStreaming::PageStoreLevel& level,
                                               const PageStreaming::PageAddress& address)
{
    constexpr uint32 kOwned = PageStreaming::kPageOwnedSamples;
    SurfaceHeightWindow window;
    // A normal page reads one sample past its stride at every spacing.
    window.Rect = SurfaceHeightRect(level, address.X, address.Z, PageStreaming::PageFieldFormat::Bc5, 0.0f);
    window.Heights.assign(static_cast<std::size_t>(window.Rect.Width()) * window.Rect.Height(), 0.0f);
    std::vector<float32> page(PageStreaming::kPageSampleCount);
    for (uint32 ownerZ = window.Rect.MinZ / kOwned; ownerZ <= window.Rect.MaxZ / kOwned; ++ownerZ)
        for (uint32 ownerX = window.Rect.MinX / kOwned; ownerX <= window.Rect.MaxX / kOwned; ++ownerX)
        {
            EXPECT_TRUE(provider.FillPage(PageStreaming::PageAddress{0, address.Level, ownerX, ownerZ}, page));
            const uint32 firstZ = std::max(window.Rect.MinZ, ownerZ * kOwned);
            const uint32 lastZ = std::min(window.Rect.MaxZ, ownerZ * kOwned + kOwned - 1u);
            const uint32 firstX = std::max(window.Rect.MinX, ownerX * kOwned);
            const uint32 lastX = std::min(window.Rect.MaxX, ownerX * kOwned + kOwned - 1u);
            for (uint32 gz = firstZ; gz <= lastZ; ++gz)
                for (uint32 gx = firstX; gx <= lastX; ++gx)
                {
                    const uint32 row = gz - ownerZ * kOwned + PageStreaming::kPageApronSamples;
                    const uint32 column = gx - ownerX * kOwned + PageStreaming::kPageApronSamples;
                    window.Heights[static_cast<std::size_t>(gz - window.Rect.MinZ) * window.Rect.Width() +
                                   (gx - window.Rect.MinX)] =
                        page[static_cast<std::size_t>(row) * PageStreaming::kPageStrideSamples + column];
                }
        }
    return window;
}

// The unit normal of ground that rises dhdx and dhdz meters a meter, as EncodeNormalSample stores it.
std::array<uint8, 2> EncodedSlopeNormal(float32 dhdx, float32 dhdz)
{
    std::array<uint8, 2> texel{};
    PageStreaming::EncodeNormalSample(Mathematics::Vector3(-dhdx, 1.0f, -dhdz).Normalize(), texel.data());
    return texel;
}

// A 250 km terrain at 0.5 samples/m, a noise base and a height scale of 300 m.
TiledTerrainConfig MakeFarFieldTestTiledConfig()
{
    TiledTerrainConfig cfg = MakeBaseTestTiledConfig(TerrainTests::GeneratedNoiseBase());
    cfg.WorldSizeX = 250000.0f;
    cfg.WorldSizeZ = 250000.0f;
    cfg.SamplesPerMeter = 0.5f;
    cfg.HeightScale = 300.0f;
    return cfg;
}

// The distance between two samples of `level`: 2^level level-0 spacings.
float32 LevelSpacing(const TiledTerrainConfig& config, uint32 level)
{
    return config.TileWorldSize / static_cast<float32>(config.TileConfig.HeightmapWidth - 1u) *
           static_cast<float32>(1u << level);
}

} // namespace

// A surface normal page of a coarse level is the slope of that level's heights in meters: the
// normalized step times HeightScale, over two of the level's samples. Heights that change on every
// sample make a wrong level spacing or height unit visible.
TEST(TerrainRegionBake, ALevel7NormalPageIsTheSlopeOfItsHeightsInMeters)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(MakeFarFieldTestTiledConfig());
    const TiledTerrainData* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(*tiled);
    constexpr uint8 kLevel = 7u;
    ASSERT_GT(levels.size(), static_cast<std::size_t>(kLevel));
    const PageStreaming::PageStoreLevel& level = levels[kLevel];
    const PageStreaming::PageAddress address{0, kLevel, level.PagesX / 2u, level.PagesZ / 2u};
    const float32 spacing = LevelSpacing(tiled->Config, kLevel);
    ASSERT_NEAR(spacing, 256.0f, 1.0f);

    SurfaceHeightWindow window;
    window.Rect = SurfaceHeightRect(level, address.X, address.Z, PageStreaming::PageFieldFormat::Bc5, spacing);
    for (uint32 gz = window.Rect.MinZ; gz <= window.Rect.MaxZ; ++gz)
        for (uint32 gx = window.Rect.MinX; gx <= window.Rect.MaxX; ++gx)
            window.Heights.push_back(0.5f + 0.2f * std::sin(0.4f * static_cast<float32>(gx)) *
                                                std::cos(0.3f * static_cast<float32>(gz)));
    std::vector<uint8> texels;
    ASSERT_TRUE(BakeSurfaceNormalPage(tiled->Config, tiled->Config.HeightScale, address, level, window, texels));

    const uint32 stride = PageStreaming::PageStrideTexels(PageStreaming::PageFieldFormat::Bc5);
    const float32 heightScale = tiled->Config.HeightScale;
    int32 worst = 0;
    float32 steepest = 0.0f;
    for (uint32 texelRow = 0; texelRow < stride; ++texelRow)
        for (uint32 texelColumn = 0; texelColumn < stride; ++texelColumn)
        {
            // Window rows and columns of this texel's sample: one sample past the stride on each side.
            const std::size_t row = texelRow + 1u;
            const std::size_t column = texelColumn + 1u;
            const std::size_t width = window.Rect.Width();
            const float32 dhdx = heightScale *
                                 (window.Heights[row * width + column + 1u] - window.Heights[row * width + column - 1u]) /
                                 (2.0f * spacing);
            const float32 dhdz = heightScale *
                                 (window.Heights[(row + 1u) * width + column] -
                                  window.Heights[(row - 1u) * width + column]) /
                                 (2.0f * spacing);
            steepest = std::max(steepest, std::max(std::abs(dhdx), std::abs(dhdz)));
            const std::array<uint8, 2> expected = EncodedSlopeNormal(dhdx, dhdz);
            const uint8* baked = &texels[(static_cast<std::size_t>(texelRow) * stride + texelColumn) * 2u];
            for (uint32 channel = 0; channel < 2u; ++channel)
                worst = std::max(worst, std::abs(static_cast<int32>(baked[channel]) -
                                                 static_cast<int32>(expected[channel])));
        }
    EXPECT_LE(worst, 1) << "a level-7 normal texel is not the slope of the level's heights in meters";
    EXPECT_GT(steepest, 0.05f) << "the heights carry no slope, so the comparison proves nothing";
    svc.DestroyTiledTerrain(handle);
}

// The atlas coarse field of a noise terrain holds the relief its level-7 pages hold: none for the
// stack TerrainNoiseStack{}, whose longest wavelength (250 m) is under level 7's cut-off (512 m).
TEST(TerrainRegionBake, TheAtlasCoarseNormalOfANoiseTerrainIsTheNormalOfItsLevel7Pages)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(MakeFarFieldTestTiledConfig());
    TiledTerrainData* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_TRUE(tiled->Config.Base.Noise.has_value());
    TerrainTests::PlaceTiledTerrainCorner(*tiled, -0.5f * tiled->Config.WorldSizeX, -0.5f * tiled->Config.WorldSizeZ);
    const std::vector<PageStreaming::PageStoreLevel> levels = TileLatticeLevels(*tiled);
    constexpr uint8 kLevel = 7u;
    ASSERT_GT(levels.size(), static_cast<std::size_t>(kLevel));
    const PageStreaming::PageStoreLevel& level = levels[kLevel];
    const PageStreaming::PageAddress address{0, kLevel, level.PagesX / 2u, level.PagesZ / 2u};
    const PageStreaming::GeneratedHeightPageProvider provider(TileNoiseLattice(*tiled));
    std::vector<uint8> page;
    ASSERT_TRUE(BakeSurfaceNormalPage(tiled->Config, tiled->Config.HeightScale, address, level,
                                      GeneratedLevelHeightWindow(provider, level, address), page));
    const float32 spacing = LevelSpacing(tiled->Config, kLevel);

    Terrain::HeightfieldData coarse(kAtlasCoarseFieldDim, kAtlasCoarseFieldDim, 0.5f);
    FillAtlasCoarseBaseField(coarse, *tiled);
    const TiledRenderExtent extent = ComputeTiledRenderExtent(tiled->Config);
    std::vector<uint8> coarseNormals;
    uint32 coarseW = 0;
    uint32 coarseH = 0;
    GenerateNormalmapFromHeightfield(coarse, extent.WorldSizeX, extent.WorldSizeZ, tiled->Config.HeightScale,
                                     coarseNormals, coarseW, coarseH);
    ASSERT_EQ(coarseW, kAtlasCoarseFieldDim);
    const auto* coarseHalves = reinterpret_cast<const uint16*>(coarseNormals.data());

    // Each coarse texel is compared with the page texel at the level-7 sample nearest to it.
    const uint32 stride = PageStreaming::PageStrideTexels(PageStreaming::PageFieldFormat::Bc5);
    const int64 apron = (stride - PageStreaming::kPageOwnedSamples) / 2u;
    const float32 texelX = extent.WorldSizeX / static_cast<float32>(kAtlasCoarseFieldDim - 1u);
    const float32 texelZ = extent.WorldSizeZ / static_cast<float32>(kAtlasCoarseFieldDim - 1u);
    uint32 compared = 0;
    uint32 mismatched = 0;
    for (uint32 texelRow = 0; texelRow < kAtlasCoarseFieldDim; ++texelRow)
        for (uint32 texelColumn = 0; texelColumn < kAtlasCoarseFieldDim; ++texelColumn)
        {
            const int64 pageColumn = std::llround(static_cast<float32>(texelColumn) * texelX / spacing) -
                                     (static_cast<int64>(address.X) * PageStreaming::kPageOwnedSamples - apron);
            const int64 pageRow = std::llround(static_cast<float32>(texelRow) * texelZ / spacing) -
                                  (static_cast<int64>(address.Z) * PageStreaming::kPageOwnedSamples - apron);
            if (pageColumn < 0 || pageRow < 0 || pageColumn >= static_cast<int64>(stride) ||
                pageRow >= static_cast<int64>(stride))
                continue;
            const std::size_t at = (static_cast<std::size_t>(texelRow) * kAtlasCoarseFieldDim + texelColumn) * 2u;
            const float32 normalX = Mathematics::HalfToFloat(coarseHalves[at]);
            const float32 normalZ = Mathematics::HalfToFloat(coarseHalves[at + 1u]);
            const float32 normalY = std::sqrt(std::max(0.0f, 1.0f - normalX * normalX - normalZ * normalZ));
            std::array<uint8, 2> fromCoarse{};
            PageStreaming::EncodeNormalSample(Mathematics::Vector3(normalX, normalY, normalZ), fromCoarse.data());
            const uint8* fromPage =
                &page[(static_cast<std::size_t>(pageRow) * stride + static_cast<std::size_t>(pageColumn)) * 2u];
            ++compared;
            if (std::abs(static_cast<int32>(fromCoarse[0]) - static_cast<int32>(fromPage[0])) > 1 ||
                std::abs(static_cast<int32>(fromCoarse[1]) - static_cast<int32>(fromPage[1])) > 1)
                ++mismatched;
        }
    EXPECT_GT(compared, 200u);
    EXPECT_EQ(mismatched, 0u) << "of " << compared
                              << " coarse texels over the level-7 page, these show relief the page does not hold";
    svc.DestroyTiledTerrain(handle);
}

// The atlas coarse field keeps a noise octave only when its cell spans two of the field's texels. On
// the editor's 250 km stack, the 4 km and longer octaves stay and the 2 km octave goes.
TEST(TerrainRegionBake, TheAtlasCoarseFieldOfA250KmNoiseTerrainDropsTheOctaveUnderTwoTexels)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    TiledTerrainConfig config = MakeFarFieldTestTiledConfig();
    config.Base.Noise =
        Terrain::TerrainNoiseStack::ForTerrainSize(config.WorldSizeX, Terrain::TerrainNoiseStack::kRollingGain);
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
    const TiledTerrainData* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    const TiledRenderExtent extent = ComputeTiledRenderExtent(tiled->Config);
    const float32 texel =
        std::max(extent.WorldSizeX, extent.WorldSizeZ) / static_cast<float32>(kAtlasCoarseFieldDim - 1u);
    ASSERT_LT(texel, 2000.0f);
    ASSERT_GT(2.0f * texel, 2000.0f) << "the 2 km octave is not between one and two texels";

    Terrain::HeightfieldData coarse(kAtlasCoarseFieldDim, kAtlasCoarseFieldDim, 0.5f);
    FillAtlasCoarseBaseField(coarse, *tiled);
    // The cut-off of 3 km lies between the cells of the 2 km and the 4 km octaves.
    Terrain::HeightfieldData expected(kAtlasCoarseFieldDim, kAtlasCoarseFieldDim, 0.5f);
    constexpr int32 kLast = static_cast<int32>(kAtlasCoarseFieldDim) - 1;
    const TerrainCorner& corner = tiled->Corner();
    FillTiledBaseRegion(expected, tiled->Config, corner.Float32X(), corner.Float32Z(), 0.0f, 0.0f, corner.Float32X(),
                        corner.Float32Z(), extent.WorldSizeX, extent.WorldSizeZ, 0, 0, kLast, kLast, 3000.0f);
    uint32 mismatched = 0;
    for (uint32 texelRow = 0; texelRow < kAtlasCoarseFieldDim; ++texelRow)
        for (uint32 texelColumn = 0; texelColumn < kAtlasCoarseFieldDim; ++texelColumn)
            if (coarse.GetSample(texelColumn, texelRow) != expected.GetSample(texelColumn, texelRow))
                ++mismatched;
    EXPECT_EQ(mismatched, 0u) << "coarse texels that keep the 2 km octave or drop the 4 km one";
    svc.DestroyTiledTerrain(handle);
}

namespace
{
// A two-tile terrain after its full bake. A spline-shaped flatten keeps a resolved spline in the
// stack. The global rules paint a height band and a slope band.
ECS::EntityHandle CreateBakedReadbackTerrain(TerrainService& svc, ECS::World& world, TerrainModifierSystem& system,
                                             TiledTerrainHandle& outHandle)
{
    outHandle = CreateResidentTiledTerrain(svc, /*tilesX*/ 2);
    RegisterModifierLifecycleEvents(world);
    const ECS::EntityHandle terrain = CreateTiledTerrainEntity(world, outHandle, 2);

    auto& splineSvc = SplineECS::SplineService::Get();
    const SplineECS::SplineHandle splineHandle =
        splineSvc.CreateSpline(Spline::SplineType::CatmullRom, /*closed*/ false);
    auto* splineData = splineSvc.GetSplineData(splineHandle);
    for (int i = 0; i < 4; ++i)
        splineData->AddPoint(
            Mathematics::Vector3(400.0f + 200.0f * static_cast<float32>(i), 0.0f, 500.0f), 40.0f);
    splineSvc.RebuildCache(splineHandle);

    const auto modEntity = world.CreateEntity();
    Components::SplineComponent splineComp{};
    splineComp.SplineDataIndex = splineHandle.Index();
    splineComp.SplineDataGeneration = splineHandle.Generation();
    world.AddComponentImmediate<Components::SplineComponent>(modEntity, splineComp);
    Components::TerrainModifierVolume vol{};
    vol.Shape = Components::TerrainVolumeShape::SplinePath;
    vol.Falloff = 8.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(modEntity, vol);
    Components::TerrainFlattenEffect fx{};
    fx.UseVolumeHeight = false;
    fx.TargetHeight = 100.0f;
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(modEntity, fx);
    world.AddComponentImmediate<Components::WorldTransform>(modEntity, Components::WorldTransform{});

    Components::TerrainSurfaceRulesEffect rules{};
    AddBandRule(rules, /*materialSlot*/ 1, Components::TerrainRuleConditionKind::HeightMeters, 20.0f, 45.0f,
                /*feather*/ 2.0f);
    AddBandRule(rules, /*materialSlot*/ 2, Components::TerrainRuleConditionKind::SlopeDegrees, 40.0f, 90.0f,
                /*feather*/ 2.0f);
    CreateGlobalRulesVolume(world, rules);

    system.Update(world, 1.0f / 60.0f);
    return terrain;
}

// The extraction system's settle-readback adopt for a raised rect of one tile: write the heights,
// refresh the tile's range and record the rect for the modifier system's region splat.
void AdoptRaisedReadback(TerrainService& svc, TiledTerrainData& tiled, TerrainTileData& tile)
{
    constexpr int32 kRectMin = 300;
    constexpr int32 kRectSize = 64;
    constexpr int32 kPeakMin = 324;
    constexpr int32 kPeakSize = 16;
    constexpr float32 kPlateauHeight = 0.5f; // normalized: 32 m, inside the height band
    constexpr float32 kPeakHeight = 5.0f;    // normalized: 320 m, above the baked range
    for (int32 z = kRectMin; z < kRectMin + kRectSize; ++z)
        for (int32 x = kRectMin; x < kRectMin + kRectSize; ++x)
        {
            const bool peak = x >= kPeakMin && x < kPeakMin + kPeakSize && z >= kPeakMin && z < kPeakMin + kPeakSize;
            tile.WritableHeightfield().SetSample(static_cast<uint32>(x), static_cast<uint32>(z),
                                       peak ? kPeakHeight : kPlateauHeight);
        }
    const float32* samples = tile.Heightfield().GetRawSamples();
    const auto [lo, hi] = std::minmax_element(samples, samples + tile.Heightfield().GetSampleCount());
    tile.CachedMinH = *lo;
    tile.CachedMaxH = *hi;
    tile.HeightBlockDim = 0;
    tile.MarkRegionDirty(kRectMin, kRectMin, kRectMin + kRectSize, kRectMin + kRectSize);
    tile.ReadbackSplatRegion.Union({kRectMin, kRectMin, kRectMin + kRectSize, kRectMin + kRectSize});
    ++tiled.Revision;
    svc.MarkGpuReadbackSplatPending();
}
} // namespace

// Heights from a GPU settle readback get a region splat on the next update with no modifier
// change. The splat matches a full splat of the same heights, and the resident height range grows.
// After the out-of-gate gather, a compose over the spline must match the baked tiles.
TEST(TerrainRegionBake, GpuReadbackHeightsGetARegionSplatThatMatchesAFullBake)
{
    ScopedTerrainService scoped;
    if (SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Shutdown();
    SplineECS::SplineService::Initialize();
    auto& svc = TerrainService::Get();

    ECS::World worldA;
    TerrainModifierSystem systemA;
    TiledTerrainHandle handleA{};
    CreateBakedReadbackTerrain(svc, worldA, systemA, handleA);
    auto* tiledA = svc.GetTiledTerrainData(handleA);
    ASSERT_NE(tiledA, nullptr);
    const float32 maxBefore = tiledA->CachedGlobalMaxH;
    const std::vector<uint8> splatBefore = Tile(tiledA, 1, 0)->Splatmap;

    AdoptRaisedReadback(svc, *tiledA, *Tile(tiledA, 1, 0));
    systemA.Update(worldA, 1.0f / 60.0f); // no modifier change: only the readback splat runs

    EXPECT_TRUE(Tile(tiledA, 1, 0)->Splatmap != splatBefore) << "the readback heights got no splat";
    EXPECT_TRUE(Tile(tiledA, 1, 0)->ReadbackSplatRegion.IsEmpty());
    EXPECT_GT(tiledA->CachedGlobalMaxH, maxBefore) << "the resident height range did not follow the readback heights";

    // Read the retained stack, with the spline-shaped volume, after the gather.
    constexpr uint32 kCountX = 200u;
    constexpr uint32 kCountZ = 80u;
    constexpr int64 kFirstX = 700;
    constexpr int64 kFirstZ = 460;
    std::vector<float32> composed;
    ASSERT_TRUE(systemA.ComposeTiledGroundBlock(*tiledA, kTiledHeightScale, /*terrainOriginY*/ 0.0f, kFirstX,
                                                kFirstZ, kCountX, kCountZ, composed));
    const int64 interior = static_cast<int64>(tiledA->Config.TileConfig.HeightmapWidth) - 1;
    for (uint32 j = 0; j < kCountZ; ++j)
        for (uint32 i = 0; i < kCountX; ++i)
        {
            const int64 gx = kFirstX + i;
            const int64 gz = kFirstZ + j;
            const float32 baked =
                Tile(tiledA, static_cast<int32>(gx / interior), static_cast<int32>(gz / interior))
                    ->Heightfield().GetSample(static_cast<uint32>(gx % interior), static_cast<uint32>(gz % interior));
            ASSERT_EQ(composed[static_cast<std::size_t>(j) * kCountX + i], baked)
                << "composed ground diverged from the baked tiles at (" << gx << "," << gz << ")";
        }

    // Terrain B: the same heights, every tile splatted by the first splat bake.
    ECS::World worldB;
    TerrainModifierSystem systemB;
    TiledTerrainHandle handleB{};
    CreateBakedReadbackTerrain(svc, worldB, systemB, handleB);
    auto* tiledB = svc.GetTiledTerrainData(handleB);
    ASSERT_NE(tiledB, nullptr);
    AdoptRaisedReadback(svc, *tiledB, *Tile(tiledB, 1, 0));
    tiledB->ResidentSplatsBaked = false;
    systemB.Update(worldB, 1.0f / 60.0f);

    EXPECT_GT(WeightedTexelCount(Tile(tiledB, 1, 0)->Splatmap), 0u)
        << "the rules placed nothing: zeros would match zeros";
    EXPECT_EQ(tiledB->CachedGlobalMaxH, tiledA->CachedGlobalMaxH)
        << "the first splat bake did not update the resident height range";
    for (int32 x = 0; x < 2; ++x)
    {
        auto* ta = Tile(tiledA, x, 0);
        auto* tb = Tile(tiledB, x, 0);
        ASSERT_EQ(ta->Heightfield().GetSampleCount(), tb->Heightfield().GetSampleCount());
        ASSERT_EQ(0, std::memcmp(ta->Heightfield().GetRawSamples(), tb->Heightfield().GetRawSamples(),
                                 ta->Heightfield().GetSampleCount() * sizeof(float32)))
            << "the two terrains have different heights at tile " << x;
        ASSERT_EQ(ta->Splatmap.size(), tb->Splatmap.size());
        EXPECT_EQ(0, std::memcmp(ta->Splatmap.data(), tb->Splatmap.data(), ta->Splatmap.size()))
            << "the readback splat differs from a full splat at tile " << x;
    }

    if (SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Shutdown();
}

// The readback splat gathers the stack outside the change gate. The gather counter sees that gather,
// and the quiet updates before and after it gather nothing.
TEST(TerrainRegionBake, GatherCountSeesReadbackSplatGather)
{
    ScopedTerrainService scoped;
    if (SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Shutdown();
    SplineECS::SplineService::Initialize();
    auto& svc = TerrainService::Get();

    ECS::World world;
    TerrainModifierSystem system;
    TiledTerrainHandle handle{};
    CreateBakedReadbackTerrain(svc, world, system, handle);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    const uint64 gathersBeforeQuiet = TerrainModifierSystem::GetGatherCount();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(TerrainModifierSystem::GetGatherCount(), gathersBeforeQuiet) << "a quiet update gathered";

    AdoptRaisedReadback(svc, *tiled, *Tile(tiled, 1, 0));
    const uint64 gathersBeforeReadback = TerrainModifierSystem::GetGatherCount();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(Tile(tiled, 1, 0)->ReadbackSplatRegion.IsEmpty()) << "the readback splat did not run";
    EXPECT_EQ(TerrainModifierSystem::GetGatherCount(), gathersBeforeReadback + 1)
        << "the readback splat's gather is not counted";

    const uint64 gathersAfterReadback = TerrainModifierSystem::GetGatherCount();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(TerrainModifierSystem::GetGatherCount(), gathersAfterReadback)
        << "the update after the readback gathered";

    if (SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Shutdown();
}

// COST PROBE (DISABLED — run with --gtest_also_run_disabled_tests, Release only).
// Times one lone tile's full bake: world-space base noise plus the modifier stack
// over 1025^2 = 1,050,625 samples. That is exactly the composition a
// camera-independent ground source runs, so the per-sample figure it prints sizes
// any corridor-shaped query against the water fill's own 300,000-corner window cap.
TEST(TerrainRegionBake, DISABLED_ComposedTileBakeCost)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 2.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    svc.LoadTile(handle, TileCoord{1, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    // Three overlapping flattens: a stack, not a single-effect best case.
    CreateFlattenModifier(world, kTiledTileWorld * 1.25f, 300.0f, 20.0f);
    CreateFlattenModifier(world, kTiledTileWorld * 1.50f, 500.0f, 24.0f);
    CreateFlattenModifier(world, kTiledTileWorld * 1.75f, 700.0f, 28.0f);

    TerrainModifierSystem system;
    const auto t0 = std::chrono::steady_clock::now();
    system.Update(world, 1.0f / 60.0f); // full bake of the one resident tile
    const double ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();

    const uint64 samples = Tile(tiled, 1, 0)->Heightfield().GetSampleCount();
    ASSERT_GT(samples, 0u);
    std::printf("[ COST ] one composed tile: %llu samples in %.2f ms (%.1f ns/sample); "
                "a 300,000-corner fill window projects to %.2f ms\n",
                static_cast<unsigned long long>(samples), ms,
                ms * 1.0e6 / static_cast<double>(samples),
                ms * 300000.0 / static_cast<double>(samples));
}

// PARITY: a region-scoped tiled re-bake produces heightfields and splatmaps
// bit-identical to a fresh full bake of the final modifier state, on every
// tile. Also asserts the region bake left the far tile untouched, which a full
// re-bake would not.
TEST(TerrainRegionBake, TiledRegionBakeMatchesFullBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    // Terrain A: full bake, then a modifier move (staying in tile 0) → region bake.
    const auto handleA = CreateResidentTiledTerrain(svc, 2);
    auto* tiledA = svc.GetTiledTerrainData(handleA);
    ASSERT_NE(tiledA, nullptr);

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTiledTerrainEntity(worldA, handleA, 2);
    auto modA = CreateFlattenModifier(worldA, 300.0f, 400.0f, 20.0f);

    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f); // full
    const uint64 vFar = Tile(tiledA, 1, 0)->HeightfieldVersion;

    auto* xf = worldA.GetComponentForWrite<Components::WorldTransform>(modA);
    ASSERT_NE(xf, nullptr);
    xf->Position.X = 250.0f;
    xf->Position.Z = 330.0f;
    systemA.Update(worldA, 1.0f / 60.0f); // region
    EXPECT_EQ(Tile(tiledA, 1, 0)->HeightfieldVersion, vFar)
        << "region bake must not re-bake the untouched tile";

    // Terrain B: fresh full bake of the FINAL modifier state.
    const auto handleB = CreateResidentTiledTerrain(svc, 2);
    auto* tiledB = svc.GetTiledTerrainData(handleB);
    ASSERT_NE(tiledB, nullptr);

    ECS::World worldB;
    CreateTiledTerrainEntity(worldB, handleB, 2);
    CreateFlattenModifier(worldB, 250.0f, 330.0f, 20.0f);

    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f); // full

    // Every tile: heightfield + splatmap bit-identical between A and B.
    for (int32 z = 0; z < static_cast<int32>(tiledA->Config.TilesPerAxisZ); ++z)
        for (int32 x = 0; x < static_cast<int32>(tiledA->Config.TilesPerAxisX); ++x)
        {
            auto* ta = Tile(tiledA, x, z);
            auto* tb = Tile(tiledB, x, z);
            ASSERT_EQ(ta->Heightfield().GetSampleCount(), tb->Heightfield().GetSampleCount());
            EXPECT_EQ(0, std::memcmp(ta->Heightfield().GetRawSamples(),
                                     tb->Heightfield().GetRawSamples(),
                                     ta->Heightfield().GetSampleCount() * sizeof(float32)))
                << "heightfield mismatch at tile (" << x << "," << z << ")";
            ASSERT_EQ(ta->Splatmap.size(), tb->Splatmap.size());
            ASSERT_FALSE(ta->Splatmap.empty());
            EXPECT_EQ(0, std::memcmp(ta->Splatmap.data(), tb->Splatmap.data(), ta->Splatmap.size()))
                << "splatmap mismatch at tile (" << x << "," << z << ")";
        }
}

// A raise that grows the global height max region-splats the touched tile, and in
// the same frame every tile's splat is byte-identical to a fresh full bake.
TEST(TerrainRegionBake, TiledRangeGrowingEditRegionSplatsToFullBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    // Terrain A: full bake at a raised target, then a further raise above the
    // procedural-noise band, so the global max grows.
    const auto handleA = CreateResidentTiledTerrain(svc, /*tilesX*/ 3);
    auto* tiledA = svc.GetTiledTerrainData(handleA);
    ASSERT_NE(tiledA, nullptr);

    // A height band between the two flatten targets: the raise moves the falloff ring into it.
    Components::TerrainSurfaceRulesEffect bandRules{};
    AddBandRule(bandRules, /*materialSlot*/ 1, Components::TerrainRuleConditionKind::HeightMeters, 140.0f,
                180.0f, /*feather*/ 5.0f);

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTiledTerrainEntity(worldA, handleA, 3);
    CreateGlobalRulesVolume(worldA, bandRules);
    // Inside tile (1,0), which spans world x in [1024,2048].
    auto modA = CreateFlattenModifier(worldA, 1536.0f, 512.0f, 100.0f); // norm 1.56
    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f); // full bake

    auto* fmA = worldA.GetComponentForWrite<Components::TerrainFlattenEffect>(modA);
    ASSERT_NE(fmA, nullptr);
    fmA->TargetHeight = 200.0f;             // grows the global max
    const std::vector<uint8> splatBefore = Tile(tiledA, 1, 0)->Splatmap;
    systemA.Update(worldA, 1.0f / 60.0f);   // region height bake + region splat
    EXPECT_TRUE(Tile(tiledA, 1, 0)->Splatmap != splatBefore) << "the raise did not change the splat of tile (1,0)";

    // Terrain B: fresh full bake of the FINAL modifier state.
    const auto handleB = CreateResidentTiledTerrain(svc, 3);
    auto* tiledB = svc.GetTiledTerrainData(handleB);
    ASSERT_NE(tiledB, nullptr);
    ECS::World worldB;
    RegisterModifierLifecycleEvents(worldB);
    CreateTiledTerrainEntity(worldB, handleB, 3);
    CreateGlobalRulesVolume(worldB, bandRules);
    CreateFlattenModifier(worldB, 1536.0f, 512.0f, 200.0f);
    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f); // full bake

    for (int32 z = 0; z < static_cast<int32>(tiledA->Config.TilesPerAxisZ); ++z)
        for (int32 x = 0; x < static_cast<int32>(tiledA->Config.TilesPerAxisX); ++x)
        {
            auto* ta = Tile(tiledA, x, z);
            auto* tb = Tile(tiledB, x, z);
            ASSERT_EQ(ta->Splatmap.size(), tb->Splatmap.size());
            ASSERT_FALSE(ta->Splatmap.empty());
            EXPECT_EQ(0, std::memcmp(ta->Splatmap.data(), tb->Splatmap.data(), ta->Splatmap.size()))
                << "splat != full bake at tile (" << x << "," << z << ")";
        }
}

// SEAM CONTINUITY + proportionality: a region edit straddling the tile 0/1 seam
// re-bakes both tiles' shared edge to identical world samples, and leaves the
// far tile (2) untouched. World-space noise makes the seam match; the far-tile
// version check discriminates against the pre-fix full re-bake.
TEST(TerrainRegionBake, TiledSeamContinuityAcrossRegionEdit)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const auto handle = CreateResidentTiledTerrain(svc, /*tilesX*/ 3);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_EQ(tiled->Config.TilesPerAxisX, 3u);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    // Straddle the seam between tile 0 ([0,1024]) and tile 1 ([1024,2048]).
    auto mod = CreateFlattenModifier(world, 1024.0f, 400.0f, 15.0f);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // full bake
    const uint64 vFar = Tile(tiled, 2, 0)->HeightfieldVersion;

    // Move it (still straddling the same seam) → region bake touching tiles 0,1.
    auto* xf = world.GetComponentForWrite<Components::WorldTransform>(mod);
    ASSERT_NE(xf, nullptr);
    xf->Position.X = 1024.0f;
    xf->Position.Z = 430.0f;
    system.Update(world, 1.0f / 60.0f);

    EXPECT_EQ(Tile(tiled, 2, 0)->HeightfieldVersion, vFar)
        << "a seam edit between tiles 0 and 1 must not re-bake tile 2";

    // Shared edge: tile0 x=w-1 (world 1024) == tile1 x=0 (world 1024) for all z.
    auto* t0 = Tile(tiled, 0, 0);
    auto* t1 = Tile(tiled, 1, 0);
    const uint32 w = t0->Heightfield().GetWidth();
    const uint32 h = t0->Heightfield().GetHeight();
    ASSERT_EQ(w, t1->Heightfield().GetWidth());
    for (uint32 z = 0; z < h; ++z)
        EXPECT_FLOAT_EQ(t0->Heightfield().GetSample(w - 1, z), t1->Heightfield().GetSample(0, z))
            << "seam sample mismatch at z=" << z;
}

// PER-DAB CPU WORK BOUND: a sculpt dab into ONE tile of a multi-tile terrain does
// O(touched tiles) work, not O(resident tiles). Each dab rescans only the tile it edits
// for its height range (RefreshTileHeightRange), so per-dab CPU cost stays flat no matter
// how many tiles are resident or how long the stroke runs. (The GPU-upload half of the
// per-dab cost — the unified region vs whole-tile height/normal/splat upload, Fix 1 — is
// exercised in the editor A/B; this bounds the modifier system's per-dab CPU contribution.)
TEST(TerrainRegionBake, StrokeDabWorkStaysTileScopedNotResidentScoped)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    constexpr uint32 kTiles = 4; // a single-tile dab must not scan all 4 resident tiles
    const auto handle = CreateResidentTiledTerrain(svc, kTiles);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, kTiles);
    auto mod = CreateFlattenModifier(world, 300.0f, 400.0f, 20.0f); // fully inside tile (0,0)
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // full bake (scans all tiles once — expected)

    for (int d = 0; d < 8; ++d)
    {
        const uint64 before = TerrainModifierSystem::GetTileHeightRescanCountForTests();
        // Re-fetch for write each dab so the move stamps the ECS change gate (a single
        // GetComponentForWrite stamps once; later direct writes would go unseen). Each
        // dab is a distinct position, all inside tile (0,0) ([0,1024]).
        auto* xf = world.GetComponentForWrite<Components::WorldTransform>(mod);
        ASSERT_NE(xf, nullptr);
        xf->Position.X = 320.0f + static_cast<float32>(d) * 8.0f;
        xf->Position.Z = 400.0f + static_cast<float32>(d) * 6.0f;
        system.Update(world, 1.0f / 60.0f);
        const uint64 dabScans = TerrainModifierSystem::GetTileHeightRescanCountForTests() - before;
        EXPECT_EQ(dabScans, 1u)
            << "dab " << d << " scanned " << dabScans << " tiles; a single-tile dab must scan 1";
    }
}

namespace
{
// Runs the modifier system until `tile`'s arrival bake is in (ModifiersApplied), at most a few
// frames past the row budget's count, and returns the frames it took.
uint32 UpdateUntilArrivalBaked(TerrainModifierSystem& system, ECS::World& world, const TerrainTileData& tile)
{
    const uint32 budgetFrames =
        (tile.Heightfield().GetHeight() + TerrainModifierSystem::kArrivalSplatRowsPerFrame - 1u) /
        TerrainModifierSystem::kArrivalSplatRowsPerFrame;
    uint32 frames = 0;
    while (!tile.ModifiersApplied && frames < budgetFrames + 4u)
    {
        system.Update(world, 1.0f / 60.0f);
        ++frames;
    }
    return frames;
}

// Stream a NEW Full tile in via the real service path (CreateEmptyTile +
// SetTileHeightfield with a full-resolution world-space-noise heightfield),
// mirroring what TileStreamingManager::IntegrateCompletedTiles does on a Full
// integrate. Leaves LodState=Full and ModifiersApplied=false, so the next
// modifier bake must scope its work to this tile alone.
void StreamInFullTile(TerrainService& svc, TiledTerrainHandle handle, TileCoord coord)
{
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    svc.CreateEmptyTile(handle, coord);
    const auto& tileCfg = tiled->Config.TileConfig;
    const float32 originX = tiled->Corner().Float32X() + coord.X * tiled->Config.TileWorldSize;
    const float32 originZ = tiled->Corner().Float32Z() + coord.Z * tiled->Config.TileWorldSize;
    Terrain::HeightfieldData hf;
    hf.Resize(tileCfg.HeightmapWidth, tileCfg.HeightmapHeight, 0.0f);
    hf.FillWithNoiseWorldSpace(Terrain::TerrainNoiseStack{}, originX, originZ,
                               tiled->Config.TileWorldSize, tiled->Config.TileWorldSize);
    float32 minH = 1e30f, maxH = -1e30f;
    const float32* s = hf.GetRawSamples();
    for (std::size_t i = 0; i < hf.GetSampleCount(); ++i)
    {
        minH = std::min(minH, s[i]);
        maxH = std::max(maxH, s[i]);
    }
    svc.SetTileHeightfield(handle, coord, std::move(hf), minH, maxH);
}

// The COARSE arrival: a heightfield at a lower resolution than the tile config, which is
// what SetTileHeightfield keys LodState::Coarse off.
//
// Mirrors the streaming job's shape, INCLUDING the ResetSplatmap that sizes the coarse splat
// (TileStreamingManager's coarse dispatch). Without that the tile arrives with an empty
// splatmap, and a test that disables the coarse bake then dies on the sizing assertion
// instead of on the material assertions it is actually about — the red arm would be
// measuring the helper, not the code under test.
void StreamInCoarseTile(TerrainService& svc, TiledTerrainHandle handle, TileCoord coord,
                        uint32 coarseRes)
{
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    svc.CreateEmptyTile(handle, coord);
    const float32 originX = tiled->Corner().Float32X() + coord.X * tiled->Config.TileWorldSize;
    const float32 originZ = tiled->Corner().Float32Z() + coord.Z * tiled->Config.TileWorldSize;
    Terrain::HeightfieldData hf;
    hf.Resize(coarseRes, coarseRes, 0.0f);
    hf.FillWithNoiseWorldSpace(Terrain::TerrainNoiseStack{}, originX, originZ,
                               tiled->Config.TileWorldSize, tiled->Config.TileWorldSize);
    float32 minH = 1e30f, maxH = -1e30f;
    const float32* s = hf.GetRawSamples();
    for (std::size_t i = 0; i < hf.GetSampleCount(); ++i)
    {
        minH = std::min(minH, s[i]);
        maxH = std::max(maxH, s[i]);
    }
    svc.SetTileHeightfield(handle, coord, std::move(hf), minH, maxH);

    // The job sizes the splat before handing the tile over; do the same, so the tile arrives
    // exactly as production delivers it.
    auto* tile = tiled->Tiles[coord].get();
    ASSERT_NE(tile, nullptr);
    ResetSplatmap(tile->Heightfield(), tile->Splatmap, tile->SplatmapWidth, tile->SplatmapHeight);
}
} // namespace

namespace
{
// A flatten circle whose square, at 1 sample a meter, is past kParallelBakeMinTexels: its bake runs in row bands.
constexpr float32 kFanOutRadius = 200.0f;
constexpr float32 kFanOutFalloff = 16.0f;
constexpr uint64 kFanOutSide = static_cast<uint64>(2.0f * (kFanOutRadius + kFanOutFalloff));
static_assert(kFanOutSide * kFanOutSide >= kParallelBakeMinTexels);

std::vector<float32> SamplesOf(const Terrain::HeightfieldData& heights)
{
    return std::vector<float32>(heights.GetRawSamples(), heights.GetRawSamples() + heights.GetSampleCount());
}

// Adds a flatten circle of kFanOutRadius at (x, z) and returns its entity.
ECS::EntityHandle AddFanOutFlatten(ECS::World& world, float32 x, float32 z)
{
    auto e = world.CreateEntity();
    Components::TerrainModifierVolume vol{};
    vol.Shape = Components::TerrainVolumeShape::Circle;
    vol.Radius = kFanOutRadius;
    vol.Falloff = kFanOutFalloff;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(e, vol);
    Components::TerrainFlattenEffect fx{};
    fx.UseVolumeHeight = false;
    fx.TargetHeight = 80.0f;
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(e, fx);
    Components::WorldTransform xf{};
    xf.Position.X = x;
    xf.Position.Z = z;
    world.AddComponentImmediate<Components::WorldTransform>(e, xf);
    return e;
}

// Five region edits of a 2 x 2 tiled terrain. With `holdHeights`, a reference holds every tile's heights during each
// edit, and `outHeldChanged` counts the held heights that the edit changed. `outHeights` gets each tile's heights.
void BakeFiveRegionEditsOfATiledTerrain(JobSystem::WorkStealingThreadPool* pool, bool holdHeights,
                                        std::vector<std::vector<float32>>& outHeights, uint32& outHeldChanged)
{
    constexpr uint32 kAxis = 2;
    ScopedTerrainService scoped; // fresh service per run (sequential, not nested)
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentSquareTiledTerrain(svc, kAxis);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ECS::World world;
    if (pool)
        world.SetJobSystem(pool);
    RegisterModifierLifecycleEvents(world);
    CreateSquareTiledTerrainEntity(world, handle, kAxis);
    const float32 terrainWorld = static_cast<float32>(kAxis) * kTiledTileWorld;
    const auto flatten = AddFanOutFlatten(world, terrainWorld * 0.5f, terrainWorld * 0.5f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    std::vector<TileCoord> coords;
    for (auto& [c, tp] : tiled->Tiles)
        coords.push_back(c);
    std::sort(coords.begin(), coords.end());
    for (uint32 edit = 0; edit < 5u; ++edit)
    {
        std::vector<std::shared_ptr<const Terrain::HeightfieldData>> held;
        std::vector<std::vector<float32>> heldBefore;
        for (const auto& c : coords)
        {
            if (!holdHeights)
                break;
            held.push_back(tiled->Tiles.at(c)->ShareHeightfield());
            heldBefore.push_back(SamplesOf(*held.back()));
        }
        world.GetComponentForWrite<Components::WorldTransform>(flatten)->Position.X += 20.0f;
        system.Update(world, 1.0f / 60.0f);
        for (std::size_t i = 0; i < held.size(); ++i)
            outHeldChanged += SamplesOf(*held[i]) != heldBefore[i] ? 1u : 0u;
    }
    for (const auto& c : coords)
        outHeights.push_back(SamplesOf(tiled->Tiles.at(c)->Heightfield()));
}

// The arrival compose of tile (2,0) of a 3 x 1 tiled terrain under a flatten. With `holdHeights`, a reference holds
// the arrival's heights during its compose, and `outHeldChanged` is 1 when the compose changed them. `outHeights` gets
// the arrival's heights.
void ComposeAnArrivalOfATiledTerrain(JobSystem::WorkStealingThreadPool* pool, bool holdHeights,
                                     std::vector<std::vector<float32>>& outHeights, uint32& outHeldChanged)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    for (int32 x = 0; x < 2; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;
    ECS::World world;
    if (pool)
        world.SetJobSystem(pool);
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    AddFanOutFlatten(world, tiled->Corner().Float32X() + 2.5f * kTiledTileWorld,
                     tiled->Corner().Float32Z() + 0.5f * kTiledTileWorld);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    StreamInFullTile(svc, handle, TileCoord{2, 0});
    const TerrainTileData& arrival = *tiled->Tiles.at(TileCoord{2, 0});
    std::shared_ptr<const Terrain::HeightfieldData> held = holdHeights ? arrival.ShareHeightfield() : nullptr;
    const std::vector<float32> heldBefore = held ? SamplesOf(*held) : std::vector<float32>{};
    UpdateUntilArrivalBaked(system, world, arrival);
    outHeldChanged += held && SamplesOf(*held) != heldBefore ? 1u : 0u;
    outHeights.push_back(SamplesOf(arrival.Heightfield()));
}

// Runs `bake` on a worker of a pool of 4, as the scheduler runs a bake; the calling thread only joins.
void RunOnAPoolWorker(const std::function<void(JobSystem::WorkStealingThreadPool*)>& bake)
{
    // Declared before the pool: the job can still be inside set_value() after the wait returns.
    std::promise<void> started;
    JobSystem::WorkStealingThreadPool pool(4);
    JobSystem::JobCounter counter;
    auto workerStarted = started.get_future();
    pool.Run([&]() {
        started.set_value();
        bake(&pool);
    }, counter);
    workerStarted.wait();
    pool.Wait(counter);
}
} // namespace

// Bakes that fan one tile's rows out to several workers while a job holds the tile's heights: five region edits of
// every tile, and an arrival's compose. The bakes write the tiles' own copies, the held heights stay as they were, and
// the tiles equal the same bakes run on one thread with no holder, sample for sample.
TEST(TerrainRegionBake, AFannedOutBakeOfTilesWhoseHeightsAJobHoldsMatchesTheSerialBake)
{
    for (const auto bake : {&BakeFiveRegionEditsOfATiledTerrain, &ComposeAnArrivalOfATiledTerrain})
    {
        std::vector<std::vector<float32>> serial, heldParallel;
        uint32 serialHeldChanged = 0, heldChanged = 0;
        bake(nullptr, false, serial, serialHeldChanged);
        RunOnAPoolWorker([&](JobSystem::WorkStealingThreadPool* pool) { bake(pool, true, heldParallel, heldChanged); });

        const char* name = bake == &BakeFiveRegionEditsOfATiledTerrain ? "region edits" : "arrival";
        EXPECT_EQ(heldChanged, 0u) << name << ": a bake wrote into heights that a job held";
        ASSERT_EQ(serial.size(), heldParallel.size()) << name;
        for (std::size_t i = 0; i < serial.size(); ++i)
            EXPECT_EQ(serial[i], heldParallel[i]) << name << ": tile index " << i << " differs from the serial bake";
    }
}

// STREAM-CHURN CONTRACT: streaming a tile in with a modifier
// present must bake ONLY the new tile — zero HeightfieldVersion bumps on the
// already-resident tiles (each version bump is a re-upload and normal regen
// trigger, so zero other bumps == zero other regens / quiescence timers preserved).
// Pre-fix this routed through a full re-bake of every resident tile (tile
// residency was folded into the terrain-state hash), so the untouched-tile
// assertions fail on old code.
// COARSE tiles get the rules too, or the streaming edge is a flat band that POPS.
//
// Material comes only from authored rows now, and every full-detail splat path gates on
// LodState == Full. A coarse tile left unbaked therefore renders the unbaked base -- which
// the surface resolves to channel 0 -- across the whole distant ring, then snaps to the
// ruled surface the moment it upgrades. That is a visible distance artifact, not a
// correctness detail, so the bake runs on the tile's own coarse grid.
//
// DISCRIMINATOR: the assertion is that the coarse splat carries the ROW'S channel, not
// merely that it is non-zero -- an unbaked coarse tile is all-zero, and a tile baked with
// the wrong range or no rows would be too.
// SPLAT DETERMINISM ACROSS A STREAM CYCLE, through the rules path.
//
// Replaces two deleted tests whose oracle was the procedural classifier's output
// (TiledTerrain.AdjacentTiles_SplatmapBoundaryConsistency and
// StreamedTileSplatIsBitIdenticalAcrossStreamCycles). The drift CLASS they guarded is real
// and outlived their mechanism: the same tile, same heights, same committed range must
// resolve to the same bytes however many times it streams through. What changed is who
// decides those bytes -- authored rows rather than a hardcoded derivation -- so the
// assertion is made against a terrain carrying a rules volume.
//
// The positive control is load-bearing here: with no rows, both cycles produce all-zero and
// byte-identity would hold for the trivial reason.
TEST(TerrainRegionBake, StreamedTileSplatIsBitIdenticalAcrossStreamCyclesUnderRules)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    for (int32 x = 0; x < 2; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    CreateGlobalRulesModifier(world);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    // First arrival. The terrain is not modifier-FREE — it carries the global rules volume,
    // which is what gives the splat any content to be deterministic about.
    StreamInFullTile(svc, handle, TileCoord{2, 0});
    for (int32 i = 0; i < 8; ++i)
        system.Update(world, 1.0f / 60.0f);
    const std::vector<uint8> first = Tile(tiled, 2, 0)->Splatmap;
    ASSERT_FALSE(first.empty());
    ASSERT_GT(WeightedTexelCount(first), 0u)
        << "the rules row placed nothing - a byte-identity check would be zeros-to-zeros";

    // Stream out, then back in with the same deterministic heights.
    svc.UnloadTile(handle, TileCoord{2, 0});
    StreamInFullTile(svc, handle, TileCoord{2, 0});
    for (int32 i = 0; i < 8; ++i)
        system.Update(world, 1.0f / 60.0f);
    const std::vector<uint8>& second = Tile(tiled, 2, 0)->Splatmap;

    ASSERT_EQ(first.size(), second.size());
    EXPECT_EQ(0, std::memcmp(first.data(), second.data(), first.size()))
        << "the tile's splat drifted across a stream-out/in cycle: same heights, same committed "
           "range, same rows, different bytes";
}

TEST(TerrainRegionBake, CoarseTileGetsTheSurfaceRulesBeforeItUpgrades)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    // One resident Full tile so the first bake commits a real splat range (the coarse pass
    // defers while the range is the [0,0] sentinel, which would collapse the rules' domain).
    svc.LoadTile(handle, TileCoord{0, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    CreateGlobalRulesModifier(world); // a meters height row targeting channel 1
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_TRUE(tiled->ResidentSplatsBaked) << "the first bake left the resident splats unbaked";

    // A coarse arrival: lower resolution than the tile config, which is what makes it Coarse.
    constexpr uint32 kCoarseRes = 17;
    StreamInCoarseTile(svc, handle, TileCoord{1, 0}, kCoarseRes);
    auto* coarse = Tile(tiled, 1, 0);
    ASSERT_NE(coarse, nullptr);
    ASSERT_EQ(coarse->LodState, TileLodState::Coarse);
    ASSERT_FALSE(coarse->CoarseSplatBaked);

    system.Update(world, 1.0f / 60.0f);

    EXPECT_TRUE(coarse->CoarseSplatBaked);
    ASSERT_EQ(coarse->SplatmapWidth, kCoarseRes) << "coarse splat not sized to the coarse grid";
    ASSERT_FALSE(coarse->Splatmap.empty());

    const std::size_t weighted = WeightedTexelCount(coarse->Splatmap);
    EXPECT_GT(weighted, 0u)
        << "the coarse tile carries NO material - it renders as the unbaked base across the "
           "streaming edge and pops on upgrade";

    std::size_t rowChannelTexels = 0;
    for (std::size_t i = 0; i + 3 < coarse->Splatmap.size(); i += 4)
        if (coarse->Splatmap[i + 1] > 0) // the rules row's MaterialSlot
            ++rowChannelTexels;
    EXPECT_GT(rowChannelTexels, 0u)
        << "coarse splat has weight but none in the row's channel - it was not the rules "
           "that wrote it";

    // The coarse pass must NOT consume the full bake: this tile still upgrades later.
    EXPECT_FALSE(coarse->ModifiersApplied)
        << "the coarse pass marked the tile fully applied - its full bake would be skipped";

    // Idempotent: a second tick must not re-bake a coarse tile that already has its rules.
    const uint64 revisionBefore = tiled->Revision;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(tiled->Revision, revisionBefore) << "the coarse pass re-baked on a quiet tick";
}

TEST(TerrainRegionBake, TiledStreamInWithModifierBakesOnlyThatTile)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    // 3-tile terrain; tiles 0 and 1 start resident (Full), tile 2 streams in.
    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_EQ(tiled->Config.TilesPerAxisX, 3u);
    for (int32 x = 0; x < 2; ++x)
    {
        auto* t = svc.LoadTile(handle, TileCoord{x, 0});
        ASSERT_NE(t, nullptr);
        t->LodState = TileLodState::Full;
    }

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    // Modifier INSIDE tile 2 (x in [2048,3072]) so the streamed tile actually
    // needs a bake — the scoped path must touch that tile and no other.
    CreateFlattenModifier(world, 2560.0f, 512.0f, 20.0f);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // full bake: tiles 0,1 → ModifiersApplied

    const uint64 v0 = Tile(tiled, 0, 0)->HeightfieldVersion;
    const uint64 v1 = Tile(tiled, 1, 0)->HeightfieldVersion;
    ASSERT_GT(v0, 0u);
    ASSERT_GT(v1, 0u);
    ASSERT_TRUE(Tile(tiled, 0, 0)->ModifiersApplied);
    ASSERT_TRUE(Tile(tiled, 1, 0)->ModifiersApplied);

    // Stream in tile 2 (real service path). SetTileHeightfield bumps its version
    // once (for the upload) and clears ModifiersApplied.
    StreamInFullTile(svc, handle, TileCoord{2, 0});
    auto* t2 = Tile(tiled, 2, 0);
    ASSERT_EQ(t2->LodState, TileLodState::Full);
    ASSERT_FALSE(t2->ModifiersApplied);
    const uint64 v2AfterStream = t2->HeightfieldVersion;

    UpdateUntilArrivalBaked(system, world, *t2); // must bake ONLY tile 2

    EXPECT_EQ(Tile(tiled, 0, 0)->HeightfieldVersion, v0)
        << "resident tile 0 must NOT re-bake / re-cook on a stream-in";
    EXPECT_EQ(Tile(tiled, 1, 0)->HeightfieldVersion, v1)
        << "resident tile 1 must NOT re-bake / re-cook on a stream-in";
    EXPECT_GT(Tile(tiled, 2, 0)->HeightfieldVersion, v2AfterStream)
        << "the streamed tile hosting the modifier must have it baked in";
    EXPECT_TRUE(Tile(tiled, 2, 0)->ModifiersApplied);

    // Quiescence: with everything applied, further ticks bake nothing anywhere.
    const uint64 v2Applied = Tile(tiled, 2, 0)->HeightfieldVersion;
    for (int i = 0; i < 3; ++i)
        system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(Tile(tiled, 0, 0)->HeightfieldVersion, v0);
    EXPECT_EQ(Tile(tiled, 1, 0)->HeightfieldVersion, v1);
    EXPECT_EQ(Tile(tiled, 2, 0)->HeightfieldVersion, v2Applied);
}

// A splat-only arrival keeps the heights it streamed in. The scene's global surface rules reach
// every tile, so every arrival bakes, but the rules write no height: the base the streaming job
// filled is already the tile's final heightfield. Re-filling it rewrote the same samples and
// re-dirtied the tile (height upload, normal regen, quadtree sync) on the frame thread for
// nothing; on the web fly-by that re-fill alone was 49 ms per arriving tile.
//
// DISCRIMINATOR: one streamed sample is moved off the base before the bake. A re-fill writes the
// base value back over it; the kept heights still hold it. The splat must still bake (positive
// control: the rules row lands), or a skipped bake would pass for the trivial reason.
TEST(TerrainRegionBake, AnArrivalOnlySurfaceRulesReachKeepsItsStreamedHeights)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    for (int32 x = 0; x < 2; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    CreateGlobalRulesModifier(world);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    StreamInFullTile(svc, handle, TileCoord{2, 0});
    auto* arrived = Tile(tiled, 2, 0);
    ASSERT_FALSE(arrived->ModifiersApplied);
    const float32 base = arrived->Heightfield().GetSample(5, 5);
    const float32 marker = base + 0.125f;
    arrived->WritableHeightfield().SetSample(5, 5, marker);
    const uint64 versionBefore = arrived->HeightfieldVersion;

    UpdateUntilArrivalBaked(system, world, *arrived);

    ASSERT_TRUE(arrived->ModifiersApplied);
    ASSERT_GT(WeightedTexelCount(arrived->Splatmap), 0u) << "the rules row placed nothing: the bake did not run";
    EXPECT_EQ(arrived->Heightfield().GetSample(5, 5), marker)
        << "the arrival's base was re-filled though only the surface rules reach it";
    EXPECT_EQ(arrived->HeightfieldVersion, versionBefore)
        << "a splat-only bake re-dirtied the arrival's heights (re-upload, normal regen)";
    EXPECT_TRUE(arrived->SplatmapDirty) << "the baked splat must still upload";
}

// An arriving tile's splat runs in row bands across the job pool, and the bands reproduce the
// serial bake byte for byte. The arrival bake was one serial call per tile on the frame thread:
// 72 ms per tile on the single-thread web build, and the threaded build's workers sat idle for it.
TEST(TerrainRegionBake, AnArrivalsSplatRunsInRowBandsAndMatchesTheSerialBake)
{
    auto arrive = [](JobSystem::WorkStealingThreadPool* pool, std::vector<uint8>& outSplat,
                     uint32& outBands) {
        ScopedTerrainService scoped;
        auto& svc = TerrainService::Get();
        TiledTerrainConfig cfg{};
        cfg.WorldSizeX = 3.0f * kTiledTileWorld;
        cfg.WorldSizeZ = kTiledTileWorld;
        cfg.HeightScale = kTiledHeightScale;
        cfg.SamplesPerMeter = 1.0f;
        const auto handle = svc.CreateTiledTerrain(cfg);
        auto* tiled = svc.GetTiledTerrainData(handle);
        ASSERT_NE(tiled, nullptr);
        for (int32 x = 0; x < 2; ++x)
            svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

        ECS::World world;
        if (pool)
            world.SetJobSystem(pool);
        RegisterModifierLifecycleEvents(world);
        CreateTiledTerrainEntity(world, handle, 3);
        CreateGlobalRulesModifier(world);
        TerrainModifierSystem system;
        system.Update(world, 1.0f / 60.0f);

        StreamInFullTile(svc, handle, TileCoord{2, 0});
        system.Update(world, 1.0f / 60.0f);
        outBands = system.GetLastBakeBandCountForTests();
        UpdateUntilArrivalBaked(system, world, *Tile(tiled, 2, 0));
        ASSERT_TRUE(Tile(tiled, 2, 0)->ModifiersApplied);
        outSplat = Tile(tiled, 2, 0)->Splatmap;
    };

    std::vector<uint8> serial, parallel;
    uint32 serialBands = 0, parallelBands = 0;
    arrive(nullptr, serial, serialBands);
    {
        // Declared before the pool: the job can still be inside set_value() after the wait returns.
        std::promise<void> started;
        JobSystem::WorkStealingThreadPool pool(4);
        JobSystem::JobCounter counter;
        auto workerStarted = started.get_future();
        pool.Run([&]() {
            started.set_value();
            arrive(&pool, parallel, parallelBands);
        }, counter);
        // The bake runs on a worker, as the scheduler runs it; the main thread only joins.
        workerStarted.wait();
        pool.Wait(counter);
    }

    EXPECT_EQ(serialBands, 0u);
    // A frame's row budget in kBakeBandRows bands.
    const auto bandRows = static_cast<uint32>(kBakeBandRows);
    EXPECT_EQ(parallelBands, (TerrainModifierSystem::kArrivalSplatRowsPerFrame + bandRows - 1u) / bandRows)
        << "the arrival's splat did not fan out across the pool";
    ASSERT_GT(WeightedTexelCount(serial), 0u) << "the rules row placed nothing: zeros would match zeros";
    ASSERT_EQ(serial.size(), parallel.size());
    EXPECT_EQ(0, std::memcmp(serial.data(), parallel.data(), serial.size()))
        << "the banded arrival splat differs from the serial one";
}

// The arrivals' surface-rules splat spends at most kArrivalSplatRowsPerFrame rows a frame on one
// terrain, however many tiles arrive together: a whole tile in one frame costs 72 ms on the
// single-thread web build and about 5 ms a tile joined into the frame on a threaded one (#3408).
// A tile stays unapplied until its last row is in.
TEST(TerrainRegionBake, ArrivalsSplatSpendsAtMostTheTerrainsRowBudgetEachFrame)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 4.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    for (int32 x = 0; x < 2; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 4);
    CreateGlobalRulesModifier(world);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    StreamInFullTile(svc, handle, TileCoord{2, 0});
    StreamInFullTile(svc, handle, TileCoord{3, 0});
    const std::array<const TerrainTileData*, 2> arrivals{Tile(tiled, 2, 0), Tile(tiled, 3, 0)};
    const uint32 rows = arrivals[0]->Heightfield().GetHeight();
    const uint32 budget = TerrainModifierSystem::kArrivalSplatRowsPerFrame;
    ASSERT_GT(rows, budget) << "a tile fits one frame's budget: nothing to spread";

    // The rows a tile has composited: its cursor while it bakes, all of them once applied.
    const auto bakedRows = [rows](const TerrainTileData& t) {
        return t.ModifiersApplied ? rows : t.ArrivalSplatNextRow;
    };
    uint32 frames = 0;
    uint32 baked = 0;
    while (!(arrivals[0]->ModifiersApplied && arrivals[1]->ModifiersApplied) && frames < 2u * rows)
    {
        system.Update(world, 1.0f / 60.0f);
        ++frames;
        const uint32 nowBaked = bakedRows(*arrivals[0]) + bakedRows(*arrivals[1]);
        EXPECT_LE(nowBaked - baked, budget) << "frame " << frames << " spent more than the terrain's budget";
        baked = nowBaked;
    }
    EXPECT_TRUE(arrivals[0]->ModifiersApplied && arrivals[1]->ModifiersApplied);
    EXPECT_EQ(frames, (2u * rows + budget - 1u) / budget);
    EXPECT_GT(WeightedTexelCount(arrivals[0]->Splatmap), 0u) << "the rules row placed nothing";
    EXPECT_GT(WeightedTexelCount(arrivals[1]->Splatmap), 0u) << "the rules row placed nothing";
}

// A Coarse tile turning Full keeps showing its coarse splat while its arrival bake runs: the
// uploaders draw ArrivalSplatStandIn, so the partly baked splat never reaches the screen. The
// bake's end drops the stand-in and marks the baked splat for upload.
TEST(TerrainRegionBake, ATileTurningFullShowsItsCoarseSplatUntilItsArrivalBakeEnds)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    for (int32 x = 0; x < 2; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    CreateGlobalRulesModifier(world);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    const TileCoord coord{2, 0};
    svc.CreateEmptyTile(handle, coord);
    constexpr uint32 kCoarse = 33;
    Terrain::HeightfieldData coarse;
    coarse.Resize(kCoarse, kCoarse, 0.0f);
    svc.SetTileHeightfield(handle, coord, std::move(coarse), 0.0f, 0.0f);
    std::vector<uint8> coarseSplat(static_cast<size_t>(kCoarse) * kCoarse * 4u, 0u);
    for (std::size_t i = 0; i + 3 < coarseSplat.size(); i += 4)
        coarseSplat[i + 1] = 255u;
    const std::vector<uint8> shown = coarseSplat;
    svc.SetTileMaps(handle, coord, std::move(coarseSplat), kCoarse, kCoarse, {}, 0, 0);
    ASSERT_EQ(Tile(tiled, 2, 0)->LodState, TileLodState::Coarse);

    StreamInFullTile(svc, handle, coord);
    const TerrainTileData& arrived = *Tile(tiled, 2, 0);
    ASSERT_EQ(arrived.LodState, TileLodState::Full);
    EXPECT_EQ(arrived.ArrivalSplatStandIn, shown) << "the coarse splat is not what the arrival shows";
    EXPECT_EQ(arrived.ArrivalSplatStandInDim, kCoarse);

    system.Update(world, 1.0f / 60.0f);
    ASSERT_FALSE(arrived.ModifiersApplied) << "one frame baked the whole tile: no stand-in phase to check";
    EXPECT_EQ(arrived.ArrivalSplatStandIn, shown) << "the stand-in left before the bake ended";

    UpdateUntilArrivalBaked(system, world, arrived);
    ASSERT_TRUE(arrived.ModifiersApplied);
    EXPECT_TRUE(arrived.ArrivalSplatStandIn.empty());
    EXPECT_TRUE(arrived.SplatmapDirty) << "the baked splat must upload";
}

// Two tiles a height modifier reaches arrive together; the second waits frames for the row budget.
// Each one's heights are composed once, on its first bake frame: composing a tile again on every
// frame it waits re-uploads its heights, regenerates its normal and syncs the quadtree each time,
// for the same samples.
TEST(TerrainRegionBake, AnArrivalWaitingForTheRowBudgetComposesItsHeightsOnce)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 4.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    for (int32 x = 0; x < 2; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 4);
    CreateGlobalRulesModifier(world);
    // A flatten across the boundary of tiles 2 and 3 (x 2048 to 4096), clear of tiles 0 and 1.
    CreateFlattenModifier(world, 3072.0f, 512.0f, 20.0f, 700.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    StreamInFullTile(svc, handle, TileCoord{2, 0});
    StreamInFullTile(svc, handle, TileCoord{3, 0});
    const TerrainTileData& first = *Tile(tiled, 2, 0);
    const TerrainTileData& second = *Tile(tiled, 3, 0);
    const uint64 firstStreamed = first.HeightfieldVersion;
    const uint64 secondStreamed = second.HeightfieldVersion;
    ASSERT_GT(first.Heightfield().GetHeight(), TerrainModifierSystem::kArrivalSplatRowsPerFrame)
        << "a tile fits one frame's budget: neither arrival waits";

    for (uint32 frame = 0; frame < 64u && !(first.ModifiersApplied && second.ModifiersApplied); ++frame)
        system.Update(world, 1.0f / 60.0f);
    ASSERT_TRUE(first.ModifiersApplied && second.ModifiersApplied);
    EXPECT_EQ(first.HeightfieldVersion, firstStreamed + 1u) << "tile 2's heights were composed more than once";
    EXPECT_EQ(second.HeightfieldVersion, secondStreamed + 1u) << "tile 3's heights were composed more than once";
}

// While a tile's arrival bake runs, its colour map keeps the one it showed while Coarse, as the
// uploaders keep its coarse splat: composing it from the partly baked splat would show the unbaked
// rows' ground on screen until the bake ends.
TEST(TerrainRegionBake, TheColorMapWaitsForAnArrivalsSplatBakeToEnd)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    for (int32 x = 0; x < 2; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    CreateGlobalRulesModifier(world);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    // The streaming path: a Coarse tile with its splat, then the Full heights and the job's
    // unbaked full-resolution splat.
    const TileCoord coord{2, 0};
    svc.CreateEmptyTile(handle, coord);
    constexpr uint32 kCoarse = 33;
    Terrain::HeightfieldData coarse;
    coarse.Resize(kCoarse, kCoarse, 0.0f);
    svc.SetTileHeightfield(handle, coord, std::move(coarse), 0.0f, 0.0f);
    svc.SetTileMaps(handle, coord, std::vector<uint8>(static_cast<size_t>(kCoarse) * kCoarse * 4u, 0u), kCoarse,
                    kCoarse, {}, 0, 0);
    system.Update(world, 1.0f / 60.0f);
    TerrainTileData& arrived = *Tile(tiled, 2, 0);
    ASSERT_FALSE(arrived.SplatColorDirty.Whole) << "the colour map never composed the coarse tile";

    StreamInFullTile(svc, handle, coord);
    const uint32 res = arrived.Heightfield().GetWidth();
    svc.SetTileMaps(handle, coord, std::vector<uint8>(static_cast<size_t>(res) * res * 4u, 0u), res, res, {}, 0, 0);
    ASSERT_FALSE(arrived.ArrivalSplatStandIn.empty());

    system.Update(world, 1.0f / 60.0f);
    ASSERT_FALSE(arrived.ModifiersApplied) << "one frame baked the whole tile: no bake to wait for";
    EXPECT_TRUE(arrived.SplatColorDirty.Whole) << "the colour map was composed from a partly baked splat";

    UpdateUntilArrivalBaked(system, world, arrived);
    ASSERT_TRUE(arrived.ModifiersApplied);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_FALSE(arrived.SplatColorDirty.Whole) << "the colour map did not compose the baked splat";
    EXPECT_EQ(arrived.ColorMap.Width, res);
}

// A coarse stand-in serves only the heights, extent and height scale it was built for: the
// extraction rebuilds it when any of them moved, so a stale one never reaches the screen.
TEST(TerrainRegionBake, ACoarseStandInGoesStaleWhenItsTileHeightsChange)
{
    constexpr uint32 kCoarse = 33;
    constexpr uint32 kTileRes = 129;
    Terrain::HeightfieldData coarse;
    coarse.Resize(kCoarse, kCoarse, 0.0f);
    coarse.FillWithNoiseWorldSpace(Terrain::TerrainNoiseStack{}, 0.0f, 0.0f, kTiledTileWorld, kTiledTileWorld);
    CoarseTileStandIn standIn;
    BuildCoarseTileStandIn(coarse, kTileRes, kTiledTileWorld, kTiledHeightScale, standIn);
    standIn.HeightfieldVersion = 7u;

    EXPECT_TRUE(standIn.Matches(kTileRes, kTiledTileWorld, kTiledHeightScale, 7u));
    EXPECT_FALSE(standIn.Matches(kTileRes, kTiledTileWorld, kTiledHeightScale, 8u)) << "new heights";
    EXPECT_FALSE(standIn.Matches(kTileRes, kTiledTileWorld, 2.0f * kTiledHeightScale, 7u)) << "new height scale";
    EXPECT_FALSE(standIn.Matches(kTileRes, 2.0f * kTiledTileWorld, kTiledHeightScale, 7u)) << "new extent";
    EXPECT_FALSE(standIn.Matches(2u * kTileRes - 1u, kTiledTileWorld, kTiledHeightScale, 7u)) << "new resolution";
}

// ZERO-WORK count oracle: a stream-in in a scene where
// NO modifier touches the tile must cost ZERO bake work — no whole-tile noise
// re-fill (rescan count flat), no version bump beyond the streaming write, no
// re-upload. Discriminates against the first-pass code, which re-baked every
// streamed tile even with no modifiers (the async worker's output duplicated on
// the schedule thread).
TEST(TerrainRegionBake, TiledStreamInModifierFreeDoesZeroBakeWork)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    for (int32 x = 0; x < 2; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    // NO modifier at all.

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // modifier-free: mark applied, no bake
    ASSERT_TRUE(Tile(tiled, 0, 0)->ModifiersApplied);
    ASSERT_TRUE(Tile(tiled, 1, 0)->ModifiersApplied);

    const uint64 v0 = Tile(tiled, 0, 0)->HeightfieldVersion;
    const uint64 v1 = Tile(tiled, 1, 0)->HeightfieldVersion;
    const uint64 rescanBefore = TerrainModifierSystem::GetTileHeightRescanCountForTests();

    StreamInFullTile(svc, handle, TileCoord{2, 0});
    const uint64 v2AfterStream = Tile(tiled, 2, 0)->HeightfieldVersion;

    system.Update(world, 1.0f / 60.0f); // must do ZERO streamed-bake work

    EXPECT_EQ(TerrainModifierSystem::GetTileHeightRescanCountForTests(), rescanBefore)
        << "modifier-free stream-in must not rescan any tile's heights";
    EXPECT_EQ(Tile(tiled, 0, 0)->HeightfieldVersion, v0);
    EXPECT_EQ(Tile(tiled, 1, 0)->HeightfieldVersion, v1);
    EXPECT_EQ(Tile(tiled, 2, 0)->HeightfieldVersion, v2AfterStream)
        << "a modifier-free streamed tile keeps its streamed base — no re-fill / bump";
    EXPECT_TRUE(Tile(tiled, 2, 0)->ModifiersApplied);
}

// SPLAT-RANGE DRIFT, height-edit path (F2): a height edit re-derives the splat
// normalization range from ComputeResidentGlobalHeightRange, which the bakes
// ASSIGN into CachedGlobal*. That aggregate is floored to the procedural noise
// band [0, 1], so an edit keeps the range residency-invariant
// (== the streaming seed) instead of collapsing it to the resident tiles'
// observed extremes. Pre-fix (aggregate seeded at the resident min/max) the first
// height edit anywhere re-armed drift for the WHOLE terrain: the floored min here
// is 0, not the > 0 floor the resident noise tiles actually reach.
TEST(TerrainRegionBake, HeightEditBakeFloorsSplatRangeToNoiseBand)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    for (int32 x = 0; x < 3; ++x)
    {
        auto* t = svc.LoadTile(handle, TileCoord{x, 0});
        ASSERT_NE(t, nullptr);
        t->LodState = TileLodState::Full;
    }

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    CreateFlattenModifier(world, 512.0f, 512.0f, 20.0f); // a height edit -> full bake

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    // The resident noise tiles reach a floor strictly above 0, but the range is
    // pinned to the band floor 0 and at least its ceiling — residency-invariant.
    EXPECT_FLOAT_EQ(tiled->CachedGlobalMinH, 0.0f)
        << "the splat range floor must be the noise band 0, not the observed tile min";
    EXPECT_GE(tiled->CachedGlobalMaxH, 1.0f)
        << "the range must still cover the full noise band";
}

// Where the full tiles reach past the nominal band on both sides, the bake's terrain range is their
// range. A coarse tile does not count, even when its range is wider.
TEST(TerrainRegionBake, HeightEditBakeRangeReadsOnlyFullTiles)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TiledTerrainHandle handle = CreateResidentTiledTerrain(svc, 3);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    TerrainTileData* coarse = Tile(tiled, 2, 0);
    coarse->LodState = TileLodState::Coarse;
    coarse->CachedMinH = -5.0f;
    coarse->CachedMaxH = 5.0f;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    // One pit below the band in tile 0 and one plateau above it in tile 1 (Height Scale 64 m).
    CreateFlattenModifier(world, 512.0f, 512.0f, -20.0f);
    CreateFlattenModifier(world, 1536.0f, 512.0f, 100.0f);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    ASSERT_EQ(coarse->CachedMinH, -5.0f);
    ASSERT_EQ(coarse->CachedMaxH, 5.0f);
    const float32 bandTop = NominalHeightBandTop(tiled->Config);
    const float32 expectedMin = std::min(Tile(tiled, 0, 0)->CachedMinH, Tile(tiled, 1, 0)->CachedMinH);
    const float32 expectedMax = std::max(Tile(tiled, 0, 0)->CachedMaxH, Tile(tiled, 1, 0)->CachedMaxH);
    ASSERT_LT(expectedMin, 0.0f);
    ASSERT_GT(expectedMax, bandTop);
    EXPECT_EQ(tiled->CachedGlobalMinH, expectedMin);
    EXPECT_EQ(tiled->CachedGlobalMaxH, expectedMax);
}

TEST(TerrainRegionBake, FullTileHeightRangeReadsOnlyFullTiles)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TiledTerrainHandle handle = CreateResidentTiledTerrain(svc, 3);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    Tile(tiled, 0, 0)->CachedMinH = 0.25f;
    Tile(tiled, 0, 0)->CachedMaxH = 0.5f;
    Tile(tiled, 1, 0)->CachedMinH = 0.125f;
    Tile(tiled, 1, 0)->CachedMaxH = 0.375f;
    TerrainTileData* coarse = Tile(tiled, 2, 0);
    coarse->LodState = TileLodState::Coarse;
    coarse->CachedMinH = -5.0f;
    coarse->CachedMaxH = 5.0f;

    float32 minH = 0.0f;
    float32 maxH = 0.0f;
    ASSERT_TRUE(FullTileHeightRange(*tiled, minH, maxH));
    EXPECT_EQ(minH, 0.125f);
    EXPECT_EQ(maxH, 0.5f);
}

TEST(TerrainRegionBake, FullTileHeightRangeIsFalseWithoutFullTile)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TiledTerrainHandle handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    Tile(tiled, 0, 0)->LodState = TileLodState::Coarse;
    Tile(tiled, 1, 0)->LodState = TileLodState::Empty;

    float32 minH = 7.0f;
    float32 maxH = 8.0f;
    EXPECT_FALSE(FullTileHeightRange(*tiled, minH, maxH));
    EXPECT_EQ(minH, 7.0f);
    EXPECT_EQ(maxH, 8.0f);
}

TEST(TerrainRegionBake, FullTileHeightRangeIsFalseWhenNoFullTileHoldsARange)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TiledTerrainHandle handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    // A Full tile with no samples holds the scan's seeds: min above max.
    for (int32 x = 0; x < 2; ++x)
    {
        Tile(tiled, x, 0)->CachedMinH = 1e30f;
        Tile(tiled, x, 0)->CachedMaxH = -1e30f;
    }

    float32 minH = 7.0f;
    float32 maxH = 8.0f;
    EXPECT_FALSE(FullTileHeightRange(*tiled, minH, maxH));
    EXPECT_EQ(minH, 7.0f);
    EXPECT_EQ(maxH, 8.0f);
}

TEST(TerrainRegionBake, FullTileHeightRangeIsTrueForAFlatRange)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TiledTerrainHandle handle = CreateResidentTiledTerrain(svc, 1);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    // A flat Full tile holds min equal to max: a range, not an inverted pair.
    Tile(tiled, 0, 0)->CachedMinH = 0.25f;
    Tile(tiled, 0, 0)->CachedMaxH = 0.25f;

    float32 minH = 0.0f;
    float32 maxH = 0.0f;
    ASSERT_TRUE(FullTileHeightRange(*tiled, minH, maxH));
    EXPECT_EQ(minH, 0.25f);
    EXPECT_EQ(maxH, 0.25f);
}

// PARITY: the streamed-tile scoped bake produces a heightfield + splatmap for
// the new tile bit-identical to a fresh full bake that had all three tiles
// resident from the start. Uses a modifier INSIDE tile 2 so the scoped path does
// the full parity work.
TEST(TerrainRegionBake, TiledStreamInBakeMatchesFullBakeForNewTile)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    auto makeThreeTile = [&]() {
        TiledTerrainConfig cfg{};
        cfg.WorldSizeX = 3.0f * kTiledTileWorld;
        cfg.WorldSizeZ = kTiledTileWorld;
        cfg.HeightScale = kTiledHeightScale;
        cfg.SamplesPerMeter = 1.0f;
        return svc.CreateTiledTerrain(cfg);
    };

    // Terrain A: tiles 0,1 resident + full bake, then stream in tile 2 → scoped bake.
    const auto handleA = makeThreeTile();
    auto* tiledA = svc.GetTiledTerrainData(handleA);
    for (int32 x = 0; x < 2; ++x)
        svc.LoadTile(handleA, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTiledTerrainEntity(worldA, handleA, 3);
    CreateFlattenModifier(worldA, 2560.0f, 512.0f, 20.0f); // inside tile 2
    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f);
    StreamInFullTile(svc, handleA, TileCoord{2, 0});
    systemA.Update(worldA, 1.0f / 60.0f);

    // Terrain B: all three tiles resident from the start → one full bake.
    const auto handleB = makeThreeTile();
    auto* tiledB = svc.GetTiledTerrainData(handleB);
    for (int32 x = 0; x < 3; ++x)
        svc.LoadTile(handleB, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World worldB;
    CreateTiledTerrainEntity(worldB, handleB, 3);
    CreateFlattenModifier(worldB, 2560.0f, 512.0f, 20.0f);
    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    auto* ta = Tile(tiledA, 2, 0);
    auto* tb = Tile(tiledB, 2, 0);
    ASSERT_EQ(ta->Heightfield().GetSampleCount(), tb->Heightfield().GetSampleCount());
    EXPECT_EQ(0, std::memcmp(ta->Heightfield().GetRawSamples(), tb->Heightfield().GetRawSamples(),
                             ta->Heightfield().GetSampleCount() * sizeof(float32)))
        << "streamed tile heightfield must match a full bake";
    ASSERT_FALSE(ta->Splatmap.empty());
    ASSERT_EQ(ta->Splatmap.size(), tb->Splatmap.size());
    EXPECT_EQ(0, std::memcmp(ta->Splatmap.data(), tb->Splatmap.data(), ta->Splatmap.size()))
        << "streamed tile splatmap must match a full bake";
}

// A tile that streams in with heights above every resident tile leaves every tile's
// splat byte-identical to a full bake, with no settle frames.
TEST(TerrainRegionBake, TiledStreamInExtendingRangeMatchesFullBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    auto makeThreeTile = [&]() {
        TiledTerrainConfig cfg{};
        cfg.WorldSizeX = 3.0f * kTiledTileWorld;
        cfg.WorldSizeZ = kTiledTileWorld;
        cfg.HeightScale = kTiledHeightScale;
        cfg.SamplesPerMeter = 1.0f;
        return svc.CreateTiledTerrain(cfg);
    };

    // Terrain A: tiles 0,1 resident + full bake; the modifier is INSIDE tile 2,
    // which streams in and raises far past the noise band.
    const auto handleA = makeThreeTile();
    auto* tiledA = svc.GetTiledTerrainData(handleA);
    for (int32 x = 0; x < 2; ++x)
        svc.LoadTile(handleA, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTiledTerrainEntity(worldA, handleA, 3);
    CreateFlattenModifier(worldA, 2560.0f, 512.0f, 300.0f); // inside tile 2, above band
    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f);       // full bake of tiles 0,1
    StreamInFullTile(svc, handleA, TileCoord{2, 0});
    systemA.Update(worldA, 1.0f / 60.0f);       // scoped bake of streamed tile 2

    // Terrain B: all three tiles resident from the start -> one full bake.
    const auto handleB = makeThreeTile();
    auto* tiledB = svc.GetTiledTerrainData(handleB);
    for (int32 x = 0; x < 3; ++x)
        svc.LoadTile(handleB, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World worldB;
    RegisterModifierLifecycleEvents(worldB);
    CreateTiledTerrainEntity(worldB, handleB, 3);
    CreateFlattenModifier(worldB, 2560.0f, 512.0f, 300.0f);
    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    // EVERY tile — not just the streamed one — must match the full bake.
    for (int32 x = 0; x < 3; ++x)
    {
        auto* ta = Tile(tiledA, x, 0);
        auto* tb = Tile(tiledB, x, 0);
        ASSERT_EQ(ta->Splatmap.size(), tb->Splatmap.size());
        ASSERT_FALSE(ta->Splatmap.empty());
        EXPECT_EQ(0, std::memcmp(ta->Splatmap.data(), tb->Splatmap.data(), ta->Splatmap.size()))
            << "resident tile " << x << " differs from a full bake";
    }
}

// The first bake of a fresh tiled terrain, with no edit, gives byte-identical splats on every
// shared tile border. A global height-in-meters rules row makes the borders hold real weights.
TEST(TerrainRegionBake, TiledCreationFirstBakeSplatHasNoTileSeam)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    // 3-tile terrain with no height modifier; every tile Full-resident from creation.
    TiledTerrainConfig cfg{};
    cfg.Base = TerrainTests::GeneratedNoiseBase();
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    for (int32 x = 0; x < 3; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    CreateGlobalRulesModifier(world);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // first bake -> BakeTiledRegion first-bake

    EXPECT_TRUE(tiled->ResidentSplatsBaked);

    // Continuous world-space-noise heights give identical rule weights on a shared border.
    auto* t0 = Tile(tiled, 0, 0);
    auto* t1 = Tile(tiled, 1, 0);
    auto* t2 = Tile(tiled, 2, 0);
    EXPECT_GT(WeightedTexelCount(t0->Splatmap), 0u)
        << "the rules row placed nothing - the border comparison below would be zeros-to-zeros";
    const TerrainTileData* leftTiles[2] = {t0, t1};
    const TerrainTileData* rightTiles[2] = {t1, t2};
    for (int32 pair = 0; pair < 2; ++pair)
    {
        const TerrainTileData* a = leftTiles[pair];
        const TerrainTileData* b = rightTiles[pair];
        const uint32 w = a->SplatmapWidth;
        const uint32 h = a->SplatmapHeight;
        ASSERT_FALSE(a->Splatmap.empty());
        ASSERT_EQ(w, b->SplatmapWidth);
        ASSERT_EQ(h, b->SplatmapHeight);
        for (uint32 z = 0; z < h; ++z)
        {
            const uint8* rightCol = &a->Splatmap[(static_cast<size_t>(z) * w + (w - 1)) * 4];
            const uint8* leftCol = &b->Splatmap[(static_cast<size_t>(z) * w + 0) * 4];
            EXPECT_EQ(0, std::memcmp(rightCol, leftCol, 4))
                << "creation splat seam: tile pair " << pair << " border differs at row " << z;
        }
    }
}

// The first GPU eval-skip bake of a fresh terrain records its tiles and marks the batch
// splat-eligible, so the GPU splat runs from the first stroke.
TEST(TerrainRegionBake, GpuFirstBakeRecordsASplatEligibleBatch)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    TiledTerrainConfig cfg{};
    cfg.Base = TerrainTests::GeneratedNoiseBase();
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    for (int32 x = 0; x < 3; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

    // Arm the GPU eval-skip path: mark the terrain whole-resident-eligible (extraction sets
    // AtlasGpuBakeEligible at runtime; the modifier system reads it). A flatten (a slice-1
    // GPU-bakeable height type) is the edit that makes the first bake record tiles into the batch.
    tiled->AtlasGpuBakeEligible = true;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);
    CreateFlattenModifier(world, 1536.0f, 512.0f, 20.0f); // in tile 1, target 20 -> in-band

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    // The bake must have taken the GPU eval-skip path (recorded tiles for GPU dispatch).
    ASSERT_FALSE(tiled->GpuBakeBatch.Tiles.empty())
        << "GPU eval-skip recorded no tile -> the batch recording path was not exercised";

    // The batch marks the GPU splat pass eligible (no paint modifiers), so it runs live from the
    // first stroke.
    EXPECT_TRUE(tiled->GpuBakeBatch.SplatEligible)
        << "GPU splat left ineligible on the first stroke";
}

// A Shape::Global volume must force the CPU bake. The GPU height kernel's
// ComputeWeight knows SHAPE_CIRCLE and SHAPE_RECTANGLE only, and there is no
// SHAPE_GLOBAL to pack one as — so a global packed as either would bake its
// authored half-extents as a footprint and produce a DIFFERENT heightfield than
// the CPU path, silently, on whichever machines have the GPU bake armed.
//
// The refusal is observable exactly where the eligible case above is: an empty
// GpuBakeBatch means the modifier pack declined and the bake stayed on the CPU.
// Same fixture as GpuFirstBakeRecordsASplatEligibleBatch, which is the positive
// control for it — that test proves this setup DOES record tiles when every
// modifier is packable.
TEST(TerrainRegionBake, GlobalVolumeForcesTheCpuBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    for (int32 x = 0; x < 3; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

    tiled->AtlasGpuBakeEligible = true;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);

    // A flatten modifier the kernel CAN bake, so the refusal below is provably
    // caused by the global volume rather than by an empty modifier set.
    CreateFlattenModifier(world, 1536.0f, 512.0f, 20.0f);

    auto globalVolume = world.CreateEntity();
    Components::TerrainModifierVolume vol{};
    vol.Shape = Components::TerrainVolumeShape::Global;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(globalVolume, vol);
    world.AddComponentImmediate<Components::WorldTransform>(globalVolume,
                                                            Components::WorldTransform{});
    Components::TerrainHeightOffsetEffect offset{};
    offset.Offset = 5.0f;
    offset.Blend = Components::TerrainModifierBlend::Add;
    world.AddComponentImmediate<Components::TerrainHeightOffsetEffect>(globalVolume, offset);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    EXPECT_TRUE(tiled->GpuBakeBatch.Tiles.empty())
        << "a Shape::Global volume was packed for the GPU height bake — the kernel has no "
           "SHAPE_GLOBAL, so it would bake the volume's authored rect extents as a footprint";
}

// A non-noise base must force the CPU bake. The GPU height kernel composes the tile
// noise (BaseFreq/BaseGain/BaseOctaves/BaseSeed) as every tile's base and has no
// heightmap input, so a heightmap-based terrain baked there would render the noise
// again — on exactly the machines that arm the GPU bake (an atlas-sized terrain).
//
// Two arms over one fixture: the noise base records tiles for the GPU (the positive
// control: this setup does reach the GPU path), the heightmap base records none and its
// CPU bake fills the untouched tile from the heightmap.
TEST(TerrainRegionBake, AHeightmapBaseKeepsTheTiledBakeOnTheCpu)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID heightmapGuid = GUID::Generate();
    ASSERT_NE(SeedNoiseHeightmap(svc, heightmapGuid), nullptr);

    struct GpuArm
    {
        TiledTerrainBase Base;
        bool ExpectGpuTiles;
    };
    TiledTerrainBase halfReliefBase = TerrainTests::GeneratedNoiseBase();
    halfReliefBase.Noise->Amplitude = 0.5f;
    const GpuArm arms[] = {
        {halfReliefBase, true},
        {svc.ResolveTiledTerrainBase(Components::TerrainBaseSource::HeightmapAsset, heightmapGuid), false},
    };
    for (const GpuArm& arm : arms)
    {
        const TiledTerrainConfig cfg = MakeBaseTestTiledConfig(arm.Base);
        const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
        auto* tiled = svc.GetTiledTerrainData(handle);
        ASSERT_NE(tiled, nullptr);
        TerrainTests::PlaceTiledTerrainCorner(*tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);
        for (int32 x = 0; x < 2; ++x)
            svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

        tiled->AtlasGpuBakeEligible = true;

        ECS::World world;
        RegisterModifierLifecycleEvents(world);
        CreateTiledTerrainEntity(world, handle, 2);
        CreateFlattenModifier(world, kBaseTerrainOriginX + 1.5f * kTiledTileWorld,
                              kBaseTerrainOriginZ + 0.5f * kTiledTileWorld, 20.0f);
        TerrainModifierSystem system;
        system.Update(world, 1.0f / 60.0f);

        EXPECT_EQ(!tiled->GpuBakeBatch.Tiles.empty(), arm.ExpectGpuTiles)
            << (arm.ExpectGpuTiles ? "the noise-base arm never reached the GPU bake, so the "
                                     "heightmap arm's empty batch proves nothing"
                                   : "a heightmap-based terrain was handed to the GPU height "
                                     "kernel, whose only base is the tile noise");
        if (arm.ExpectGpuTiles)
        {
            EXPECT_EQ(tiled->GpuBakeBatch.BaseAmplitude, 0.5f)
                << "the GPU batch lost the noise stack's Amplitude (the volume's Weight)";
        }
        else
        {
            ExpectTileMatchesUntiledBase(*Tile(tiled, 0, 0), *tiled, MakeUntiledBaseOracle(cfg),
                                         37, "CPU bake of a heightmap base");
        }
        svc.DestroyTiledTerrain(handle);
    }
}

// A SURFACE RULES effect must not refuse the GPU HEIGHT bake. Rules write the splatmap and never
// the heightfield, but the pack used to `continue` past only PaintLayer and treat every other
// effect kind as an unimplemented HEIGHT effect — so authoring one rules modifier anywhere on a
// terrain dropped the WHOLE terrain's height bake to the CPU, a cliff with no cause in the maths.
//
// Same fixture as GpuFirstBakeRecordsASplatEligibleBatch (its positive control: that test proves
// this setup records tiles when every modifier is packable) and the inverse of
// GlobalVolumeForcesTheCpuBake (its negative control: a genuinely unpackable modifier empties the
// batch). A non-empty batch here therefore means the pack accepted the rules-carrying volume.
TEST(TerrainRegionBake, ARulesEffectDoesNotRefuseTheGpuHeightBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    TiledTerrainConfig cfg{};
    cfg.Base = TerrainTests::GeneratedNoiseBase();
    cfg.WorldSizeX = 3.0f * kTiledTileWorld;
    cfg.WorldSizeZ = kTiledTileWorld;
    cfg.HeightScale = kTiledHeightScale;
    cfg.SamplesPerMeter = 1.0f;
    const auto handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    for (int32 x = 0; x < 3; ++x)
        svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

    tiled->AtlasGpuBakeEligible = true;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 3);

    // A rectangle volume carrying BOTH a height effect the kernel can bake and a rules effect it
    // now composites into the splat. Pre-fix the rules effect alone emptied the batch.
    auto volume = world.CreateEntity();
    Components::TerrainModifierVolume vol{};
    vol.Shape = Components::TerrainVolumeShape::Rectangle;
    vol.RectHalfX = 200.0f;
    vol.RectHalfZ = 200.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(volume, vol);
    Components::WorldTransform xf{};
    xf.Position.X = 1536.0f;
    xf.Position.Z = 512.0f;
    world.AddComponentImmediate<Components::WorldTransform>(volume, xf);

    Components::TerrainFlattenEffect flatten{};
    flatten.TargetHeight = 20.0f;
    // An ABSOLUTE target: UseVolumeHeight defaults true, and the kernel has no reference-height
    // lookup, so leaving it on would refuse the bake for a reason that has nothing to do with rules.
    flatten.UseVolumeHeight = false;
    flatten.Blend = Components::TerrainModifierBlend::Add;
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(volume, flatten);

    Components::TerrainSurfaceRulesEffect rules{};
    rules.RuleCount = 1;
    rules.Rules[0].MaterialSlot = 1;
    rules.Rules[0].Strength = 1.0f;
    world.AddComponentImmediate<Components::TerrainSurfaceRulesEffect>(volume, rules);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    EXPECT_FALSE(tiled->GpuBakeBatch.Tiles.empty())
        << "a rules effect refused the GPU HEIGHT bake — it contributes no height at all, so the "
           "whole terrain fell back to the CPU for a modifier that never touches a heightfield";
    // And the rules reached the splat kernel rather than being silently dropped on the way.
    EXPECT_TRUE(tiled->GpuBakeBatch.SplatEligible);
    ASSERT_EQ(tiled->GpuBakeBatch.SurfaceRules.size(), 1u);
    EXPECT_EQ(tiled->GpuBakeBatch.SurfaceRules[0].MaterialSlot, 1u);
    // Exactly one packed HEIGHT row: the flatten. The rules effect packs no height record.
    EXPECT_EQ(tiled->GpuBakeBatch.Modifiers.size(), 1u)
        << "the rules effect packed a height modifier row it has no business packing";
}

// A POOLED flatten (Blend = Average) must force the CPU bake. Pooling is a
// cross-modifier accumulate-then-apply and the kernel evaluates one modifier
// record per texel with no scratch to accumulate into — and its blend switch
// falls THROUGH to Add for any id it does not implement, so an Average row would
// not be ignored, it would bake a route as an additive raise on whichever
// machines have the GPU bake armed.
//
// Same fixture and the same observable as GlobalVolumeForcesTheCpuBake: an empty
// GpuBakeBatch means the modifier pack declined. ARulesEffectDoesNotRefuseTheGpu
// HeightBake above is the positive control — it proves this setup DOES record
// tiles when every modifier is packable.
//
// The Set arm runs first as this test's own control, so a refusal here cannot be
// blamed on the volume, the target or the fixture.
TEST(TerrainRegionBake, APooledFlattenForcesTheCpuBake)
{
    const auto bakeWithBlend = [](Components::TerrainModifierBlend blend) {
        ScopedTerrainService scoped;
        auto& svc = TerrainService::Get();

        TiledTerrainConfig cfg{};
        cfg.Base = TerrainTests::GeneratedNoiseBase();
        cfg.WorldSizeX = 3.0f * kTiledTileWorld;
        cfg.WorldSizeZ = kTiledTileWorld;
        cfg.HeightScale = kTiledHeightScale;
        cfg.SamplesPerMeter = 1.0f;
        const auto handle = svc.CreateTiledTerrain(cfg);
        auto* tiled = svc.GetTiledTerrainData(handle);
        if (!tiled)
            return false;
        for (int32 x = 0; x < 3; ++x)
            svc.LoadTile(handle, TileCoord{x, 0})->LodState = TileLodState::Full;

        tiled->AtlasGpuBakeEligible = true;

        ECS::World world;
        RegisterModifierLifecycleEvents(world);
        CreateTiledTerrainEntity(world, handle, 3);

        auto volume = world.CreateEntity();
        Components::TerrainModifierVolume vol{};
        vol.Shape = Components::TerrainVolumeShape::Rectangle;
        vol.RectHalfX = 200.0f;
        vol.RectHalfZ = 200.0f;
        world.AddComponentImmediate<Components::TerrainModifierVolume>(volume, vol);
        Components::WorldTransform xf{};
        xf.Position.X = 1536.0f;
        xf.Position.Z = 512.0f;
        world.AddComponentImmediate<Components::WorldTransform>(volume, xf);

        Components::TerrainFlattenEffect flatten{};
        flatten.TargetHeight = 20.0f;
        // An ABSOLUTE target: the kernel has no reference-height lookup, so
        // leaving UseVolumeHeight on would refuse the bake for a reason that has
        // nothing to do with the blend under test.
        flatten.UseVolumeHeight = false;
        flatten.Blend = blend;
        world.AddComponentImmediate<Components::TerrainFlattenEffect>(volume, flatten);

        TerrainModifierSystem system;
        system.Update(world, 1.0f / 60.0f);

        return !tiled->GpuBakeBatch.Tiles.empty();
    };

    EXPECT_TRUE(bakeWithBlend(Components::TerrainModifierBlend::Set))
        << "positive control: the same absolute flatten with a Set blend must record GPU bake "
           "tiles, or the refusal below proves nothing";
    EXPECT_FALSE(bakeWithBlend(Components::TerrainModifierBlend::Average))
        << "a pooled flatten was packed for the GPU height bake — the kernel's blend switch falls "
           "through to Add, so it would bake the route as an additive raise instead of averaging";
}

// A raise stroke that grows the height range, then a tile that streams in next:
// every tile's splat is byte-identical to a full bake of the final stack.
TEST(TerrainRegionBake, TiledStreamInAfterARangeGrowingStrokeMatchesFullBake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    auto makeFourTile = [&]() {
        TiledTerrainConfig cfg{};
        cfg.Base = TerrainTests::GeneratedNoiseBase();
        cfg.WorldSizeX = 4.0f * kTiledTileWorld;
        cfg.WorldSizeZ = kTiledTileWorld;
        cfg.HeightScale = kTiledHeightScale;
        cfg.SamplesPerMeter = 1.0f;
        return svc.CreateTiledTerrain(cfg);
    };

    // Terrain A: tiles 0,1,2 resident + full bake; a raise in tile 1 grows the
    // range; then tile 3 streams in.
    const auto handleA = makeFourTile();
    auto* tiledA = svc.GetTiledTerrainData(handleA);
    for (int32 x = 0; x < 3; ++x)
        svc.LoadTile(handleA, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World worldA;
    RegisterModifierLifecycleEvents(worldA);
    CreateTiledTerrainEntity(worldA, handleA, 4);
    // The global rules volume reaches every tile, so the arrival bakes its own splat.
    CreateGlobalRulesModifier(worldA);
    auto modA = CreateFlattenModifier(worldA, 1536.0f, 512.0f, 100.0f); // tile 1
    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f); // full bake

    auto* fmA = worldA.GetComponentForWrite<Components::TerrainFlattenEffect>(modA);
    ASSERT_NE(fmA, nullptr);
    fmA->TargetHeight = 300.0f;           // grows the global max
    systemA.Update(worldA, 1.0f / 60.0f); // region splat of the edit

    StreamInFullTile(svc, handleA, TileCoord{3, 0});
    UpdateUntilArrivalBaked(systemA, worldA, *Tile(tiledA, 3, 0));

    // Terrain B: all four tiles resident from the start -> one full bake.
    const auto handleB = makeFourTile();
    auto* tiledB = svc.GetTiledTerrainData(handleB);
    for (int32 x = 0; x < 4; ++x)
        svc.LoadTile(handleB, TileCoord{x, 0})->LodState = TileLodState::Full;

    ECS::World worldB;
    RegisterModifierLifecycleEvents(worldB);
    CreateTiledTerrainEntity(worldB, handleB, 4);
    CreateGlobalRulesModifier(worldB);
    CreateFlattenModifier(worldB, 1536.0f, 512.0f, 300.0f);
    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    EXPECT_GT(WeightedTexelCount(Tile(tiledB, 3, 0)->Splatmap), 0u)
        << "the rules row placed nothing on the arrival: zeros would match zeros";
    for (int32 x = 0; x < 4; ++x)
    {
        auto* ta = Tile(tiledA, x, 0);
        auto* tb = Tile(tiledB, x, 0);
        ASSERT_EQ(ta->Splatmap.size(), tb->Splatmap.size()) << "tile " << x;
        ASSERT_FALSE(ta->Splatmap.empty());
        EXPECT_EQ(0, std::memcmp(ta->Splatmap.data(), tb->Splatmap.data(), ta->Splatmap.size()))
            << "tile " << x << " differs from a full bake after a stroke and a stream-in";
    }
}

// COARSE-TILE RENDERING: bilinear-upsampling a coarse tile's heightfield to the
// unified region resolution yields a non-zero surface (not a flat hole) that
// approximates the Full bake within a documented tolerance. Endpoints are exact,
// so shared tile edges stay crack-free.
TEST(TerrainRegionBake, CoarseUpsampleApproximatesFullAndPreservesEndpoints)
{
    constexpr uint32 kCoarseDim = 129; // production coarse resolution
    constexpr uint32 kFullDim = 513;   // ~4:1 upsample (production is up to 8:1)
    constexpr float32 kTileWorld = 512.0f;

    auto fill = [&](uint32 dim) {
        Terrain::HeightfieldData hf;
        hf.Resize(dim, dim, 0.0f);
        hf.FillWithNoiseWorldSpace(Terrain::TerrainNoiseStack{}, 0.0f, 0.0f, kTileWorld, kTileWorld);
        return hf;
    };
    const Terrain::HeightfieldData full = fill(kFullDim);
    const Terrain::HeightfieldData coarse = fill(kCoarseDim);

    std::vector<float32> up;
    UpsampleHeightfieldBilinear(coarse.GetRawSamples(), kCoarseDim, up, kFullDim);
    ASSERT_EQ(up.size(), static_cast<std::size_t>(kFullDim) * kFullDim);

    float32 sumAbs = 0.0f, maxErr = 0.0f, hMin = 1e30f, hMax = -1e30f;
    for (uint32 z = 0; z < kFullDim; ++z)
        for (uint32 x = 0; x < kFullDim; ++x)
        {
            const float32 f = full.GetSample(x, z);
            const float32 u = up[static_cast<std::size_t>(z) * kFullDim + x];
            hMin = std::min(hMin, u);
            hMax = std::max(hMax, u);
            maxErr = std::max(maxErr, std::abs(u - f));
            sumAbs += std::abs(u);
        }
    EXPECT_GT(sumAbs, 0.0f) << "coarse upsample must be non-zero (not a flat/black hole)";

    const float32 range = hMax - hMin;
    ASSERT_GT(range, 0.0f);
    // Documented tolerance: the coarse cell undersamples the top noise octave, so
    // error is bounded by (not equal to) the per-cell variation. 30% of the field
    // range is a comfortable ceiling for a transient, distance-only approximation.
    EXPECT_LT(maxErr, 0.30f * range) << "coarse upsample diverges too far from Full";

    // Endpoints exact → shared tile edges are bit-identical across slots.
    EXPECT_FLOAT_EQ(up[0], coarse.GetSample(0, 0));
    EXPECT_FLOAT_EQ(up[kFullDim - 1], coarse.GetSample(kCoarseDim - 1, 0));
    EXPECT_FLOAT_EQ(up[static_cast<std::size_t>(kFullDim - 1) * kFullDim],
                    coarse.GetSample(0, kCoarseDim - 1));
    EXPECT_FLOAT_EQ(up[static_cast<std::size_t>(kFullDim) * kFullDim - 1],
                    coarse.GetSample(kCoarseDim - 1, kCoarseDim - 1));
}

// COARSE SHARED-EDGE PARITY (the C8 shared-edge lesson): two adjacent coarse
// tiles upsampled independently must agree bit-for-bit along their shared edge,
// so the unified texture has no seam while tiles stream at coarse LOD.
TEST(TerrainRegionBake, CoarseUpsampleSharedEdgeMatchesAcrossTiles)
{
    constexpr uint32 kCoarseDim = 129;
    constexpr uint32 kRegionDim = 257;
    constexpr float32 kTileWorld = 256.0f;

    auto coarseAt = [&](float32 originX) {
        Terrain::HeightfieldData hf;
        hf.Resize(kCoarseDim, kCoarseDim, 0.0f);
        hf.FillWithNoiseWorldSpace(Terrain::TerrainNoiseStack{}, originX, 0.0f, kTileWorld, kTileWorld);
        return hf;
    };
    const Terrain::HeightfieldData a = coarseAt(0.0f);
    const Terrain::HeightfieldData b = coarseAt(kTileWorld); // adjacent along +X

    std::vector<float32> upA, upB;
    UpsampleHeightfieldBilinear(a.GetRawSamples(), kCoarseDim, upA, kRegionDim);
    UpsampleHeightfieldBilinear(b.GetRawSamples(), kCoarseDim, upB, kRegionDim);

    for (uint32 z = 0; z < kRegionDim; ++z)
    {
        const float32 aRight = upA[static_cast<std::size_t>(z) * kRegionDim + (kRegionDim - 1)];
        const float32 bLeft = upB[static_cast<std::size_t>(z) * kRegionDim + 0];
        EXPECT_FLOAT_EQ(aRight, bLeft) << "coarse shared edge diverges at row z=" << z;
    }
}

// COARSE-ADJACENT-TO-FULL STOMP (the common frontier case, which the
// coarse<->coarse oracle does not cover): a coarse tile's patch must NOT
// overwrite the boundary texel shared with a resident-Full neighbor. That texel
// carries the Full side's exact + modifier-applied height; a coarse write there
// (approximate, modifier-free) leaves a persistent seam trench. The interior
// clamp excludes it. Pre-fix (full-region patch) the shared column is stomped.
TEST(TerrainRegionBake, CoarsePatchDoesNotStompFullNeighborSharedEdge)
{
    constexpr uint32 kCoarseDim = 33;
    constexpr uint32 kRegionDim = 129;              // = tile resolution
    constexpr uint32 kInterior = kRegionDim - 1;    // shared-edge stride
    constexpr uint32 kUnifiedW = 2 * kInterior + 1; // two tiles overlap the middle column
    constexpr float32 kTileWorld = 256.0f;

    // A Full sentinel a coarse upsample will never produce.
    constexpr float32 kFullSentinel = -999.0f;
    std::vector<float32> unified(static_cast<std::size_t>(kUnifiedW) * kRegionDim, kFullSentinel);

    // Tile 0 (coarse) at world origin 0.
    Terrain::HeightfieldData coarse0;
    coarse0.Resize(kCoarseDim, kCoarseDim, 0.0f);
    coarse0.FillWithNoiseWorldSpace(Terrain::TerrainNoiseStack{}, 0.0f, 0.0f, kTileWorld, kTileWorld);
    std::vector<float32> up0;
    UpsampleHeightfieldBilinear(coarse0.GetRawSamples(), kCoarseDim, up0, kRegionDim);

    // Tile 0's +X neighbor (tile 1) is resident Full → the clamp drops tile 0's
    // rightmost (shared) column.
    CoarsePatchNeighbors nb;
    nb.RightFull = true;
    const CoarsePatchRect pr = ComputeCoarsePatchRect(kRegionDim, nb);
    ASSERT_EQ(pr.X0, 0u);
    ASSERT_EQ(pr.Z0, 0u);
    ASSERT_EQ(pr.Width, kRegionDim - 1u) << "a +X-Full neighbor must drop the shared column";
    ASSERT_EQ(pr.Height, kRegionDim);

    // Patch tile 0 into the unified buffer at dstX=0 using the clamped rect
    // (mirrors the extraction copy).
    std::vector<float32> patch;
    ExtractSubBlock(up0.data(), kRegionDim, pr.X0, pr.Z0, pr.Width, pr.Height, patch);
    for (uint32 z = 0; z < pr.Height; ++z)
        for (uint32 x = 0; x < pr.Width; ++x)
            unified[static_cast<std::size_t>(pr.Z0 + z) * kUnifiedW + (pr.X0 + x)] =
                patch[static_cast<std::size_t>(z) * pr.Width + x];

    // The shared column (texel kInterior) belongs to Full tile 1 — untouched.
    for (uint32 z = 0; z < kRegionDim; ++z)
        EXPECT_FLOAT_EQ(unified[static_cast<std::size_t>(z) * kUnifiedW + kInterior], kFullSentinel)
            << "coarse patch stomped the Full neighbor's shared column at z=" << z;

    // Discrimination: WITHOUT the clamp (no Full neighbors → full region) the patch
    // spans the shared column, and the coarse value there is not the Full sentinel.
    const CoarsePatchRect fullRect = ComputeCoarsePatchRect(kRegionDim, CoarsePatchNeighbors{});
    ASSERT_EQ(fullRect.Width, kRegionDim);
    EXPECT_NE(up0[kInterior], kFullSentinel)
        << "the coarse value at the shared column differs from Full — proving the stomp is real";
}

// Paint-only region bake proportionality: a paint-only (splat)
// edit on a tiled terrain must NOT bump any tile's HeightfieldVersion, must NOT
// bump tiled.Revision — heights are untouched, so a re-upload and normal regen would
// be pure waste. Pre-fix (unconditional rescan + version bumps) fails this.
TEST(TerrainRegionBake, TiledPaintOnlyEditDoesNotBumpHeightOrRevision)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const auto handle = CreateResidentTiledTerrain(svc, /*tilesX*/ 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);

    // A splat-only paint modifier well inside tile (0,0) ([0,1024]).
    auto paintEntity = world.CreateEntity();
    {
        Components::TerrainModifierVolume paintVol{};
        paintVol.Shape = Components::TerrainVolumeShape::Circle;
        paintVol.Radius = 60.0f;
        paintVol.Falloff = 15.0f;
        world.AddComponentImmediate<Components::TerrainModifierVolume>(paintEntity, paintVol);

        Components::TerrainPaintLayerEffect paint{};
        paint.LayerIndex = 1;
        paint.Strength = 0.8f;
        world.AddComponentImmediate<Components::TerrainPaintLayerEffect>(paintEntity, paint);
        Components::WorldTransform xf{};
        xf.Position.X = 300.0f;
        xf.Position.Z = 400.0f;
        world.AddComponentImmediate<Components::WorldTransform>(paintEntity, xf);
    }

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // initial full bake

    const uint64 v00 = Tile(tiled, 0, 0)->HeightfieldVersion;
    const uint64 v10 = Tile(tiled, 1, 0)->HeightfieldVersion;
    const uint64 revisionAfterFull = tiled->Revision;
    ASSERT_GT(v00, 0u);

    // Paint drag (move the splat stamp, staying inside tile 0) → region bake,
    // splat-only.
    auto* xf = world.GetComponentForWrite<Components::WorldTransform>(paintEntity);
    ASSERT_NE(xf, nullptr);
    xf->Position.X = 250.0f;
    xf->Position.Z = 330.0f;
    system.Update(world, 1.0f / 60.0f);

    EXPECT_EQ(Tile(tiled, 0, 0)->HeightfieldVersion, v00)
        << "paint-only edit must not bump the edited tile's HeightfieldVersion";
    EXPECT_EQ(Tile(tiled, 1, 0)->HeightfieldVersion, v10);
    EXPECT_EQ(tiled->Revision, revisionAfterFull)
        << "paint-only edit must not bump tiled.Revision";
    // The splat still updated (the paint actually ran).
    EXPECT_TRUE(Tile(tiled, 0, 0)->SplatmapDirty);
}

// A paint of 8 m on a tile of 1025 x 1025 samples recomposes the colour map over the splat rect that the paint baked,
// not over the whole tile. The compose marks the texels it composed as the map's dirty rect.
TEST(TerrainRegionBake, APaintDabRecomposesTheColorMapOverItsSplatRectOnly)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, /*tilesX*/ 1);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const ECS::EntityHandle terrainEntity = CreateTiledTerrainEntity(world, handle, 1);
    Components::TerrainGrass grass{};
    grass.GroundDarkening = 0.55f;
    world.AddComponentImmediate<Components::TerrainGrass>(terrainEntity, grass);

    // An 8 m paint of layer 1 over the grass layer, well inside the tile, at strength 0 until the dab.
    const ECS::EntityHandle paintEntity = world.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Circle;
    volume.Radius = 4.0f;
    volume.Falloff = 0.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(paintEntity, volume);
    Components::TerrainPaintLayerEffect paint{};
    paint.LayerIndex = 1;
    paint.Strength = 0.0f;
    world.AddComponentImmediate<Components::TerrainPaintLayerEffect>(paintEntity, paint);
    Components::WorldTransform transform{};
    transform.Position.X = 300.0f;
    transform.Position.Z = 400.0f;
    world.AddComponentImmediate<Components::WorldTransform>(paintEntity, transform);

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    TerrainTileData* tile = Tile(tiled, 0, 0);
    ASSERT_EQ(tile->SplatmapWidth, 1025u);
    ASSERT_TRUE(tile->ColorMap.IsActive()) << "the grass wrote no colour map, so the test measures nothing";
    tile->ColorMap.Dirty = false;
    const uint64 composedVersion = tile->ColorMap.Version;

    world.GetComponentForWrite<Components::TerrainPaintLayerEffect>(paintEntity)->Strength = 1.0f;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_GT(tile->ColorMap.Version, composedVersion) << "the paint changed no texel of the colour map";
    ASSERT_TRUE(tile->ColorMap.Dirty);
    const uint64 composedTexels = static_cast<uint64>(tile->ColorMap.DirtyMaxX - tile->ColorMap.DirtyMinX)
        * (tile->ColorMap.DirtyMaxZ - tile->ColorMap.DirtyMinZ);
    // At 1 sample a meter: the 9 samples of the paint's 8 m box, one sample of rounding and the splat bake's pad of 3
    // samples on each side.
    constexpr uint64 kSplatRectSide = 9u + 2u * (1u + 3u);
    constexpr uint64 kSplatRectTexels = kSplatRectSide * kSplatRectSide;
    EXPECT_LE(composedTexels, kSplatRectTexels) << "the dab composed " << composedTexels << " texels of the tile's "
                                                << 1025u * 1025u;

    // The rect compose leaves the bytes of a whole compose.
    const std::vector<uint8> rectComposed = tile->ColorMap.Pixels;
    tile->MarkSplatChanged();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(tile->ColorMap.Pixels == rectComposed) << "the rect compose left other bytes than a whole compose";
}

// ---------------------------------------------------------------------------
// Normal regen (quality-sweep slice 1, scope 4): a tile's normalmap is baked ONCE at cook time from
// BASE noise on the job thread and NEVER regenerated after a modifier bake, so the tiled path shipped
// stale base-noise normals (the dark-shard shading in the #505 investigation) and the coarse path
// shipped ZEROED (flat-up) normals. The fix regenerates the normal from the tile's POST-modifier heights
// at upload (both Full and coarse paths). These lock the regen SEMANTICS the extraction now relies on.
// ---------------------------------------------------------------------------

// DISCRIMINATOR: shipping the cook-time base-noise normal (the bug) keeps the base normals; the fix
// ships normals regenerated from the post-modifier heights. A modifier edit must change them, else the
// regen is a no-op and the dark-shard persists.
TEST(TerrainNormalRegen, PostModifierHeightsYieldDifferentNormalsThanStaleBase)
{
    Terrain::HeightfieldData hf(65, 65);
    hf.FillWithNoise(4.0f, 1.0f, 5, 7); // the cook-time base noise (what the stale normalmap reflects)

    std::vector<uint8> baseNormals;
    uint32 w = 0, h = 0;
    GenerateNormalmapFromHeightfield(hf, 128.0f, 128.0f, 32.0f, baseNormals, w, h);

    // A modifier raises a central region -> the post-modifier heightfield the extraction regenerates from.
    for (int32 z = 25; z <= 40; ++z)
        for (int32 x = 25; x <= 40; ++x)
            hf.SetSample(static_cast<uint32>(x), static_cast<uint32>(z),
                         hf.GetSample(static_cast<uint32>(x), static_cast<uint32>(z)) + 1.0f);

    std::vector<uint8> postNormals;
    uint32 pw = 0, ph = 0;
    GenerateNormalmapFromHeightfield(hf, 128.0f, 128.0f, 32.0f, postNormals, pw, ph);
    ASSERT_EQ(baseNormals.size(), postNormals.size());

    uint32 diffs = 0;
    for (size_t i = 0; i < baseNormals.size(); ++i)
        if (baseNormals[i] != postNormals[i])
            ++diffs;
    EXPECT_GT(diffs, 0u)
        << "post-modifier normals identical to the base-noise normals -> the regen picked up nothing "
           "(the stale-normal dark-shard bug)";
}

// DISCRIMINATOR: the shipped coarse path uploaded ALL-ZERO (flat-up) normals; the fix regenerates real
// gradient normals from the upsampled coarse heights. A sloped coarse field must yield non-zero components.
TEST(TerrainNormalRegen, CoarsePathProducesRealGradientNotZeros)
{
    Terrain::HeightfieldData coarse(33, 33);
    for (uint32 z = 0; z < 33; ++z)
        for (uint32 x = 0; x < 33; ++x)
            coarse.SetSample(x, z, 0.7f * (static_cast<float32>(x) / 32.0f)); // +X ramp -> real gradient

    std::vector<uint8> normals;
    uint32 w = 0, h = 0;
    GenerateNormalmapFromHeightfield(coarse, 64.0f, 64.0f, 40.0f, normals, w, h);
    ASSERT_EQ(normals.size(), static_cast<size_t>(33) * 33 * 4);

    bool anyNonZero = false;
    for (uint8 b : normals)
        if (b != 0)
        {
            anyNonZero = true;
            break;
        }
    EXPECT_TRUE(anyNonZero)
        << "coarse normals all zero -> the flat-up stand-in, not the regenerated gradient";
}

// CONTENT ASSERT (finding-1 diagnosis, SPM=2 tile-shaped normal seam): a tile that reaches Full carries a
// DETAILED (tilted) normal because its normal is generated over the TILE world footprint, while the
// whole-terrain coarse-field fallback a slot-LESS tile resolves through is generated over the whole
// TERRAIN footprint — so its per-texel slope is ~ (terrainSize / tileSize) smaller and the normal
// collapses toward flat-up. This is the mechanism behind a flat trapezoid in the terrain: the flat tile is
// slot-less and reads the (flat by construction) coarse normal, NOT a stale slot normal — every atlas
// slot-writing path co-uploads a freshly regenerated full normal with the height (patchSlot /
// patchSlotRegion in TerrainExtractionSystem), so a resident Full tile cannot carry a coarse normal. This
// oracle locks both halves of that invariant: the Full-tile normal is markedly non-flat (a regression
// that generated it at the wrong world scale would flat-shade EVERY resident tile), and the coarse
// fallback is, by construction, the flat one. The 20x ratio is a 10240 m terrain of 512 m tiles.
TEST(TerrainNormalRegen, AtlasFullTileNormalIsDetailedWhileCoarseFallbackIsFlat)
{
    constexpr uint32 dim = 65;
    constexpr float32 kTileWorld = 512.0f;       // one tile
    constexpr float32 kTerrainWorld = 10240.0f;  // 20x20 tiles
    constexpr float32 kOracleHeightScale = 256.0f;

    // Real high-frequency relief across the tile (what a Full tile's cooked heightfield holds).
    Terrain::HeightfieldData hf(dim, dim);
    for (uint32 z = 0; z < dim; ++z)
        for (uint32 x = 0; x < dim; ++x)
        {
            const float32 u = static_cast<float32>(x) / static_cast<float32>(dim - 1);
            const float32 v = static_cast<float32>(z) / static_cast<float32>(dim - 1);
            hf.SetSample(x, z, 0.5f + 0.25f * std::sin(u * 12.0f) * std::cos(v * 9.0f));
        }

    std::vector<uint8> tileNormals, coarseNormals;
    uint32 w = 0, h = 0;
    GenerateNormalmapFromHeightfield(hf, kTileWorld, kTileWorld, kOracleHeightScale, tileNormals, w, h);
    GenerateNormalmapFromHeightfield(hf, kTerrainWorld, kTerrainWorld, kOracleHeightScale, coarseNormals, w, h);
    ASSERT_EQ(tileNormals.size(), coarseNormals.size());
    ASSERT_EQ(tileNormals.size(), static_cast<size_t>(dim) * dim * 4u);

    auto meanTangential = [](const std::vector<uint8>& normals) -> double {
        const uint16* halves = reinterpret_cast<const uint16*>(normals.data());
        const size_t texels = normals.size() / 4u;
        double acc = 0.0;
        for (size_t i = 0; i < texels; ++i)
        {
            const double nx = Mathematics::HalfToFloat(halves[i * 2 + 0]);
            const double nz = Mathematics::HalfToFloat(halves[i * 2 + 1]);
            acc += std::sqrt(nx * nx + nz * nz);
        }
        return texels ? acc / static_cast<double>(texels) : 0.0;
    };

    const double tileTangential = meanTangential(tileNormals);
    const double coarseTangential = meanTangential(coarseNormals);

    EXPECT_GT(tileTangential, 0.05)
        << "Full-tile normal is (near) flat -> a resident tile would flat-shade like the coarse fallback";
    EXPECT_LT(coarseTangential, tileTangential * 0.25)
        << "coarse fallback normal is not markedly flatter than the tile normal -> the flat-trapezoid "
           "diagnosis (a slot-less tile reads the whole-terrain coarse normal) would not hold";
}

// DISCRIMINATOR (R2, atlas normal seam): the atlas keeps each tile's normal in a DISJOINT slot, so the
// two copies of a shared tile boundary must be bit-equal or lighting/specular seams grid every tile
// edge on sloped terrain. Passing each tile its Full axis neighbour makes both slots compute the shared
// boundary texel from the SAME samples -> bit-identical. WITHOUT neighbours the border central-difference
// clamps one-sided on each side and the two copies diverge (the seam). Two REAL adjacent tiles with
// different content (payload, not the analytic packer oracle).
TEST(TerrainNormalRegen, AdjacentTileBoundaryNormalBitEqualWithNeighbor)
{
    constexpr uint32 dim = 65;
    constexpr int32 interior = static_cast<int32>(dim) - 1; // 64: A's x=64 == B's x=0 (shared column)
    auto H = [](int32 gx, int32 gz) {
        return 0.30f + 0.15f * std::sin(gx * 0.09f) + 0.10f * std::cos(gz * 0.07f);
    };
    Terrain::HeightfieldData A(dim, dim), B(dim, dim);
    for (uint32 z = 0; z < dim; ++z)
        for (uint32 x = 0; x < dim; ++x)
        {
            A.SetSample(x, z, H(static_cast<int32>(x), static_cast<int32>(z)));              // A: gx = x
            B.SetSample(x, z, H(interior + static_cast<int32>(x), static_cast<int32>(z)));   // B: gx = 64 + x
        }

    auto texel = [](const std::vector<uint8>& n, uint32 x, uint32 z) {
        uint32 v;
        std::memcpy(&v, &n[(static_cast<size_t>(z) * dim + x) * 4], sizeof(v));
        return v;
    };

    // WITH neighbours: A's +X neighbour is B (neighborRight), B's -X neighbour is A (neighborLeft).
    std::vector<uint8> nA, nB;
    uint32 w = 0, h = 0;
    GenerateNormalmapFromHeightfield(A, 100.0f, 100.0f, 20.0f, nA, w, h, nullptr, &B, nullptr, nullptr);
    GenerateNormalmapFromHeightfield(B, 100.0f, 100.0f, 20.0f, nB, w, h, &A, nullptr, nullptr, nullptr);
    for (uint32 z = 0; z < dim; ++z)
        EXPECT_EQ(texel(nA, dim - 1, z), texel(nB, 0, z))
            << "shared boundary normal must be bit-equal across the two slots, row " << z;

    // WITHOUT neighbours: the clamped one-sided differences diverge (proves the test is discriminating).
    std::vector<uint8> nA0, nB0;
    GenerateNormalmapFromHeightfield(A, 100.0f, 100.0f, 20.0f, nA0, w, h);
    GenerateNormalmapFromHeightfield(B, 100.0f, 100.0f, 20.0f, nB0, w, h);
    uint32 diffs = 0;
    for (uint32 z = 0; z < dim; ++z)
        if (texel(nA0, dim - 1, z) != texel(nB0, 0, z))
            ++diffs;
    EXPECT_GT(diffs, 0u) << "boundary normals should diverge WITHOUT neighbours (test not discriminating)";
}

namespace
{
// Heights that hold the cases a float16 store that truncates or flushes subnormals gets wrong: slopes whose components
// fall in the float16 subnormal range (rows 0-15), a spread of slopes (rows 16-47), and a wall of about 88 degrees
// (rows 48-64) beside flat ground. The rows between the parts are walls along X.
Terrain::HeightfieldData HalfEdgeCaseHeights(uint32 dim)
{
    Terrain::HeightfieldData heights(dim, dim);
    for (uint32 z = 0; z < dim; ++z)
        for (uint32 x = 0; x < dim; ++x)
        {
            const float32 fx = static_cast<float32>(x);
            const float32 fz = static_cast<float32>(z);
            float32 height = x < dim / 2u ? 0.1f : 0.9f;
            if (z < 16u)
                height = fx * 2.0e-7f * (fz + 1.0f);
            else if (z < 48u)
                height = 0.5f + 0.3f * std::sin(0.37f * fx + 0.11f * fz) * std::cos(0.23f * fz);
            heights.SetSample(x, z, height);
        }
    return heights;
}

// Component `component` (0 = x, 1 = z) of texel (x, z) of an R16G16_FLOAT normal map `dim` texels wide.
uint16 StoredNormalHalf(const std::vector<uint8>& normalmap, uint32 dim, uint32 x, uint32 z, uint32 component)
{
    uint16 half = 0;
    std::memcpy(&half, &normalmap[(static_cast<size_t>(z) * dim + x) * 4u + component * 2u], sizeof(half));
    return half;
}
} // namespace

// Both normal generators store each texel's slope (dh/dx, dh/dz, meters per meter) as the nearest float16
// (Mathematics::FloatToHalf: round to nearest, ties to even, subnormals kept). The heights hold the cases a converter
// that truncates or flushes subnormals to zero gets wrong; the last two checks prove that they are there.
TEST(TerrainNormalRegen, SlopesAreStoredAsTheNearestHalf)
{
    constexpr uint32 kNormalDim = 65;
    constexpr float32 kNormalWorldSize = 64.0f;
    constexpr float32 kNormalHeightScale = 100.0f;
    constexpr float32 kSmallestNormalHalf = 6.103515625e-05f; // 2^-14
    constexpr int32 kRegionMin = 8;
    constexpr int32 kRegionMax = 56;
    const Terrain::HeightfieldData heights = HalfEdgeCaseHeights(kNormalDim);
    // The generators' spacing: the world size over the sample intervals, in units of the height scale.
    const float32 spacing = kNormalWorldSize / (static_cast<float32>(kNormalDim - 1u) * kNormalHeightScale);

    std::vector<uint8> full;
    uint32 w = 0, h = 0;
    GenerateNormalmapFromHeightfield(heights, kNormalWorldSize, kNormalWorldSize, kNormalHeightScale, full, w, h);
    ASSERT_EQ(full.size(), static_cast<size_t>(kNormalDim) * kNormalDim * 4u);
    std::vector<uint8> region(full.size(), 0xFFu);
    GenerateNormalmapRegionFromHeightfield(heights, kNormalWorldSize, kNormalWorldSize, kNormalHeightScale, region, kRegionMin,
                                           kRegionMin, kRegionMax, kRegionMax);

    uint32 fullMisses = 0, regionMisses = 0, subnormals = 0, roundedAway = 0;
    std::string firstMiss;
    for (uint32 z = 0; z < kNormalDim; ++z)
        for (uint32 x = 0; x < kNormalDim; ++x)
        {
            const Mathematics::Vector2 slope = heights.ComputeSlopeWithNeighbor(
                static_cast<int32>(x), static_cast<int32>(z), spacing, spacing, nullptr, nullptr, nullptr, nullptr);
            const bool inRegion = static_cast<int32>(x) >= kRegionMin && static_cast<int32>(x) <= kRegionMax &&
                                  static_cast<int32>(z) >= kRegionMin && static_cast<int32>(z) <= kRegionMax;
            const float32 components[2] = {slope.x, slope.y};
            for (uint32 c = 0; c < 2u; ++c)
            {
                const uint16 expected = Mathematics::FloatToHalf(components[c]);
                const uint16 stored = StoredNormalHalf(full, kNormalDim, x, z, c);
                if (stored != expected && fullMisses++ == 0u)
                    firstMiss = std::format("texel ({}, {}) component {}: {} stored as 0x{:04x}, nearest 0x{:04x}", x,
                                            z, c, components[c], stored, expected);
                if (inRegion && StoredNormalHalf(region, kNormalDim, x, z, c) != expected)
                    ++regionMisses;
                const float32 magnitude = std::abs(components[c]);
                if (magnitude > 0.0f && magnitude < kSmallestNormalHalf)
                    ++subnormals;
                if (std::abs(Mathematics::HalfToFloat(expected)) > magnitude)
                    ++roundedAway;
            }
        }
    EXPECT_EQ(fullMisses, 0u) << "GenerateNormalmapFromHeightfield; the first: " << firstMiss;
    EXPECT_EQ(regionMisses, 0u) << "GenerateNormalmapRegionFromHeightfield";
    EXPECT_GT(subnormals, 0u) << "no component in the float16 subnormal range";
    EXPECT_GT(roundedAway, 0u) << "no component whose nearest float16 is farther from zero";
}

// A tile edge with no neighbor (the terrain's outer edge, or a tile whose neighbor is not Full) takes the slope of a
// one-sided difference over one spacing: on a plane it stores the plane's slope, as the interior does. Half of it
// there draws a line where a face crosses the edge.
TEST(TerrainNormalRegen, AnEdgeWithNoNeighborStoresTheWholeSlope)
{
    constexpr uint32 kDim = 33;
    constexpr float32 kWorld = 32.0f;
    constexpr float32 kScale = 50.0f;
    constexpr float32 kRiseX = 0.03f; // normalized height per sample along X: 1.5 m a meter
    constexpr float32 kRiseZ = -0.01f;
    Terrain::HeightfieldData plane(kDim, kDim);
    for (uint32 z = 0; z < kDim; ++z)
        for (uint32 x = 0; x < kDim; ++x)
            plane.SetSample(x, z, 0.5f + kRiseX * static_cast<float32>(x) + kRiseZ * static_cast<float32>(z));
    std::vector<uint8> normalmap;
    uint32 w = 0, h = 0;
    GenerateNormalmapFromHeightfield(plane, kWorld, kWorld, kScale, normalmap, w, h);
    const float32 slopeX = Mathematics::HalfToFloat(StoredNormalHalf(normalmap, kDim, kDim / 2u, kDim / 2u, 0u));
    const float32 slopeZ = Mathematics::HalfToFloat(StoredNormalHalf(normalmap, kDim, kDim / 2u, kDim / 2u, 1u));
    ASSERT_NEAR(slopeX, kRiseX * kScale, 1e-2f) << "the interior's slope";
    for (const uint32 edge : {0u, kDim - 1u})
        for (uint32 i = 0; i < kDim; ++i)
        {
            EXPECT_EQ(Mathematics::HalfToFloat(StoredNormalHalf(normalmap, kDim, edge, i, 0u)), slopeX)
                << "column " << edge << ", row " << i;
            EXPECT_EQ(Mathematics::HalfToFloat(StoredNormalHalf(normalmap, kDim, i, edge, 1u)), slopeZ)
                << "row " << edge << ", column " << i;
        }
}

// Work-quiescence oracle: an idle spherical terrain carrying
// static modifiers must bake NOTHING after the initial settle. The planet layer version
// advances only on a real bake (WritePlanetModifierLayer, gated by a non-empty footprint diff
// AND the modifier change gate), so a version that holds constant across idle frames is a
// zero-bake count oracle.
TEST(TerrainRegionBake, IdleSphericalTerrainWithModifiersBakesNothing)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle handle = CreateBakedTerrain(svc);
    CreatePlanetEntity(world, handle);
    CreateNoiseModifier(world, 2000.0f, 0.0f); // on the surface: the bake writes pages
    world.SwapLifecycleEvents();

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // initial full sphere bake (no baseline yet)
    const uint64 settled = svc.PlanetLayerVersion();
    EXPECT_GT(settled, 0u) << "the initial bake must produce a sphere sculpt";

    // Idle frames: nothing changed, so neither the change gate nor the region diff has
    // any work — the version must not advance.
    for (int i = 0; i < 8; ++i)
    {
        world.SwapLifecycleEvents();
        system.Update(world, 1.0f / 60.0f);
    }
    EXPECT_EQ(svc.PlanetLayerVersion(), settled)
        << "an idle spherical terrain with static modifiers must bake nothing";
}

// PLANET-RESIZE ORACLE (sculpt-content remap slice): a PlanetRadius change is a terrain-STATE
// change for the modifier bake — footprints are authored in world metres, so the resize moves
// every modifier's angular footprint and the modifier layer must re-derive at the new radius.
// DISCRIMINATING: ComputeTerrainStateHash folds Domain + PlanetRadius (spherical only); without
// that fold the change-gate hash matches the baseline and the resize bakes nothing, leaving the
// baked modifier content scaled with the planet.
TEST(TerrainRegionBake, PlanetRadiusChangeTriggersFullSphereRebake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle handle = CreateBakedTerrain(svc);
    const ECS::EntityHandle planet = CreatePlanetEntity(world, handle);
    CreateNoiseModifier(world, 2000.0f, 0.0f); // on the surface: the bake writes pages
    world.SwapLifecycleEvents();

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // initial full sphere bake
    uint64 settled = svc.PlanetLayerVersion();
    EXPECT_GT(settled, 0u);
    for (int i = 0; i < 4; ++i) // settle: idle frames bake nothing
    {
        world.SwapLifecycleEvents();
        system.Update(world, 1.0f / 60.0f);
    }
    settled = svc.PlanetLayerVersion();

    // The resize: the same edit an inspector PlanetRadius commit lands.
    world.GetComponentForWrite<Components::Terrain>(planet)->PlanetRadius = 6000.0f;
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_GT(svc.PlanetLayerVersion(), settled)
        << "a planet radius change must trigger the full sphere modifier re-bake";
    const TerrainService::PlanetPageOverlay* overlay = svc.FindPlanetPageOverlay(planet);
    ASSERT_TRUE(overlay && overlay->Modifiers);
    const uint32 faceSamples = PlanetFaceSamples(6000.0, 0.5f);
    EXPECT_TRUE(overlay->Modifiers->FitsLevels(PageStreaming::BuildPageStoreLevels(faceSamples, faceSamples)))
        << "the modifier layer must be made again on the lattice of the new radius";

    // And it settles again: the new radius becomes the baseline, idle frames bake nothing.
    const uint64 afterResize = svc.PlanetLayerVersion();
    for (int i = 0; i < 4; ++i)
    {
        world.SwapLifecycleEvents();
        system.Update(world, 1.0f / 60.0f);
    }
    EXPECT_EQ(svc.PlanetLayerVersion(), afterResize)
        << "the resize must not leave the bake gate churning";
}

// A modifier-free planet opened after a scene with another base input: the empty full bake records no
// layer change, so the planet reads unedited.
TEST(TerrainRegionBake, UneditedPlanetOpenedAfterAnotherSceneRecordsNoLayerChange)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    TerrainModifierSystem system;

    ECS::World firstScene;
    RegisterModifierLifecycleEvents(firstScene);
    const ECS::EntityHandle firstPlanet = CreatePlanetEntity(firstScene, CreateBakedTerrain(svc));
    firstScene.GetComponentForWrite<Components::Terrain>(firstPlanet)->BaseSource =
        Components::TerrainBaseSource::Flat;
    firstScene.SwapLifecycleEvents();
    system.Update(firstScene, 1.0f / 60.0f);
    ASSERT_EQ(svc.PlanetLayerVersion(), 0u) << "the first gather of a modifier-free scene must bake nothing";

    svc.ResetPlanetSculpt();
    ECS::World secondScene;
    RegisterModifierLifecycleEvents(secondScene);
    const ECS::EntityHandle planet = CreatePlanetEntity(secondScene, CreateBakedTerrain(svc));
    secondScene.SwapLifecycleEvents();
    for (int i = 0; i < 4; ++i)
    {
        system.Update(secondScene, 1.0f / 60.0f);
        secondScene.SwapLifecycleEvents();
    }

    EXPECT_FALSE(svc.PlanetHeightLayerNeedsSave(planet, GUID::Null()));
    EXPECT_EQ(svc.PlanetLayerVersion(), 0u) << "an empty full bake must not record a layer change";
    EXPECT_EQ(PlanetLayerHeight(svc, planet, Mathematics::Vector3(0.0f, 1.0f, 0.0f)), 0.0f);
}

// A saved sculpt made for another Planet Radius is kept: a dab neither replaces it nor marks it for a
// save that would write over its file, and the refusal states the radius range the sculpt fits.
TEST(TerrainRegionBake, ADabOnAPlanetOfAnotherSizeKeepsTheLayerItHolds)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const ECS::EntityHandle kPlanet(7, 1);
    constexpr uint32 kSavedFaceSamples = 1025u;
    constexpr uint32 kResizedFaceSamples = 2049u;
    constexpr float32 kTexel = 1.0f;
    const std::vector<PageStreaming::PageStoreLevel> levels =
        PageStreaming::BuildPageStoreLevels(kSavedFaceSamples, kSavedFaceSamples);
    const std::vector<float32> deltas(4u, 1.0f);
    svc.WritePlanetPageLayer(kPlanet, levels, 0u, PageStreaming::PageSampleRect{10u, 10u, 11u, 11u}, deltas);
    const GUID layer = GUID::Generate();
    svc.MarkPlanetHeightLayerSaved(kPlanet, layer, svc.FindPlanetPageOverlay(kPlanet)->SculptVersion);
    const std::shared_ptr<PageStreaming::HeightPageLayer> saved = svc.FindPlanetPageOverlay(kPlanet)->Layer;
    EXPECT_TRUE(svc.PlanetSculptRefusal(kPlanet, kSavedFaceSamples, kTexel).empty());

    svc.BeginPlanetSculptStroke(kPlanet, kResizedFaceSamples);
    svc.ApplyPlanetSculptDab(kPlanet, kResizedFaceSamples,
                             PlanetSculptDab(Mathematics::Vector3(0.0f, 1.0f, 0.0f), 0.05f, 2.0f));
    EXPECT_EQ(svc.FindPlanetPageOverlay(kPlanet)->Layer, saved) << "the dab dropped the layer the planet held";
    EXPECT_FALSE(svc.PlanetHeightLayerNeedsSave(kPlanet, layer)) << "a save would write over the held layer";
    // At one sample a meter, PlanetFaceSamples is 1025 for a radius of 647 m to 651 m.
    const std::string refusal = svc.PlanetSculptRefusal(kPlanet, kResizedFaceSamples, kTexel);
    EXPECT_NE(refusal.find("Planet Radius from 647\xC2\xA0m to 651\xC2\xA0m"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("kept on disk"), std::string::npos) << refusal;
    EXPECT_EQ(refusal.find("samples"), std::string::npos) << "an author cannot act on a sample count";
    EXPECT_EQ(refusal.find("Samples Per Meter"), std::string::npos) << "a planet's Inspector shows no such row";
}

// The key of a planet's layer is the whole entity handle: another version of the same slot finds no layer.
TEST(TerrainRegionBake, APlanetLayerIsNotFoundByAnotherVersionOfItsSlot)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const ECS::EntityHandle written(7, 1);
    const ECS::EntityHandle reused(7, 2);
    const std::vector<PageStreaming::PageStoreLevel> levels = PageStreaming::BuildPageStoreLevels(1025u, 1025u);
    const std::vector<float32> deltas(4u, 1.0f);
    svc.WritePlanetPageLayer(written, levels, 0u, PageStreaming::PageSampleRect{10u, 10u, 11u, 11u}, deltas);

    ASSERT_NE(svc.FindPlanetPageOverlay(written), nullptr);
    EXPECT_TRUE(svc.PlanetHeightLayerNeedsSave(written, GUID::Null()));
    EXPECT_EQ(svc.FindPlanetPageOverlay(reused), nullptr) << "slot 7 at version 2 found the layer of version 1";
    EXPECT_FALSE(svc.PlanetHeightLayerNeedsSave(reused, GUID::Null()));
}

// ---- Flatten / Stamp on spherical (planet) terrain ---------------------------------------------
//
// A planet has no planar heightfield: modifiers bake world-meter offsets into the planet's modifier
// height page layer, added to the closed-form base relief (CBTTerrain::PlanetRelief). The surface
// radius at a direction is planetRadius + relief(dir) + layers(dir). Flatten levels that surface
// toward a radial target by emitting the offset that cancels the relief:
//   layers(dir) = weight * (targetRadius - planetRadius - relief(dir))
// so surface = lerp(planetRadius + relief(dir), targetRadius, weight) — the radial analogue of the
// planar h' = lerp(h, target, weight). These oracles sample the layers by direction
// (PlanetLayerHeight) and reconstruct the surface with the closed-form relief.

namespace
{
// Build an orthonormal tangent frame at unit direction N and return the unit direction at angular
// offset `angle` (radians) from N along azimuth `phi` — a point on the sphere inside a cap of
// half-angle `angle`.
Dir3 DirAtAngularOffset(Dir3 n, float32 angle, float32 phi)
{
    const Mathematics::Vector3 t1 = CBTTerrain::AnyTangent(Mathematics::Vector3(n.x, n.y, n.z));
    const Mathematics::Vector3 t2 = {n.y * t1.z - n.z * t1.y, n.z * t1.x - n.x * t1.z, n.x * t1.y - n.y * t1.x};
    const float32 ca = std::cos(angle), sa = std::sin(angle);
    const float32 cp = std::cos(phi), sp = std::sin(phi);
    return {n.x * ca + (t1.x * cp + t2.x * sp) * sa, n.y * ca + (t1.y * cp + t2.y * sp) * sa,
            n.z * ca + (t1.z * cp + t2.z * sp) * sa};
}

// The height, in meters, the layers of planet `planet` add in direction `d`.
float32 LayerHeight(const TerrainService& svc, ECS::EntityHandle planet, Dir3 d)
{
    return PlanetLayerHeight(svc, planet, Mathematics::Vector3(d.x, d.y, d.z));
}

// The level-0 samples a side of the height pages of the test planet (CreatePlanetEntity: radius
// 2000 m, 2 samples a meter).
uint32 TestPlanetFaceSamples()
{
    return PlanetFaceSamples(2000.0, 0.5f);
}
} // namespace

// A Flatten modifier dragged over a planet must actually flatten the heightmap under the
// ring. With UseEntityHeight (the drag default) the target radius is the entity's distance from the
// planet centre. Oracle: across a fan of directions inside the footprint the reconstructed surface
// radius collapses to a near-constant plateau at the target — even though the underlying relief
// varies by many metres there (discrimination) — and the far hemisphere is untouched.
TEST(TerrainRegionBake, SphereFlattenLevelsBaseReliefToEntityRadius)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle handle = CreateBakedTerrain(svc);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, handle); // PlanetRadius = 2000

    // Explicit relief so the oracle params are known AND the entity-read plumbing is exercised.
    Components::TerrainPlanetRelief relief{};
    relief.Amplitude = 200.0f;
    relief.Frequency = 6.0f;
    relief.Octaves = 3u;
    world.AddComponentImmediate<Components::TerrainPlanetRelief>(planetE, relief);

    constexpr float32 kPlanetRadius = 2000.0f;
    const Dir3 dirN = Normalize3({1.0f, 0.7f, 0.4f});
    // Entity well above the surface → an elevated, unambiguous plateau target.
    constexpr float32 kTargetRadius = 2200.0f;
    const Dir3 pos = {dirN.x * kTargetRadius, dirN.y * kTargetRadius, dirN.z * kTargetRadius};
    CreateSphereFlattenModifier(world, pos, /*radius*/ 250.0f, /*falloff*/ 50.0f,
                                /*useEntityHeight*/ true, /*targetHeight*/ 0.0f);
    world.SwapLifecycleEvents();

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // initial full sphere bake
    EXPECT_GT(svc.PlanetLayerVersion(), 0u) << "the flatten bake must produce a sphere sculpt";

    auto reliefAt = [&](Dir3 d) {
        return CBTTerrain::PlanetRelief(d.x, d.y, d.z, relief.Amplitude, relief.Frequency,
                                        relief.Octaves);
    };
    auto surfaceRadiusAt = [&](Dir3 d) {
        return kPlanetRadius + reliefAt(d) + LayerHeight(svc, planetE, d);
    };

    // Fan of directions strictly inside the footprint radius (Radius/R = 0.125 rad; sample <= 0.09).
    float32 surfMin = 1e30f, surfMax = -1e30f, reliefMin = 1e30f, reliefMax = -1e30f, surfSum = 0.0f;
    int32 count = 0;
    for (float32 a : {0.0f, 0.03f, 0.06f, 0.09f})
        for (float32 phi : {0.0f, 1.57079633f, 3.14159265f, 4.71238898f})
        {
            const Dir3 d = DirAtAngularOffset(dirN, a, phi);
            const float32 s = surfaceRadiusAt(d);
            const float32 r = reliefAt(d);
            surfMin = std::min(surfMin, s);
            surfMax = std::max(surfMax, s);
            reliefMin = std::min(reliefMin, r);
            reliefMax = std::max(reliefMax, r);
            surfSum += s;
            ++count;
            if (a == 0.0f)
                break; // the centre is one point regardless of azimuth
        }
    const float32 surfSpread = surfMax - surfMin;
    const float32 reliefSpread = reliefMax - reliefMin;
    const float32 surfMean = surfSum / static_cast<float32>(count);

    // Discrimination: the footprint genuinely spans varying relief (so a "flat" result is meaningful).
    EXPECT_GT(reliefSpread, 10.0f) << "test not discriminating: the relief is nearly flat here";
    // Flattening: the reconstructed surface collapses to a near-constant plateau — the bumps are gone.
    EXPECT_LT(surfSpread, std::max(1.5f, 0.15f * reliefSpread))
        << "surface still bumpy: flatten did not cancel the base relief (spread " << surfSpread
        << " m vs relief spread " << reliefSpread << " m)";
    // Levels to the target radius (the entity's distance from centre).
    EXPECT_NEAR(surfMean, kTargetRadius, std::max(1.5f, 0.15f * reliefSpread))
        << "flatten did not level to the entity-radius target";

    // The opposite hemisphere is untouched (SET semantics — offset 0 outside every footprint).
    EXPECT_NEAR(LayerHeight(svc, planetE, {-dirN.x, -dirN.y, -dirN.z}), 0.0f, 1e-3f);
}

// UseEntityHeight = false: the target radius is planetRadius + TargetHeight (a signed radial offset
// from the nominal surface). Also asserts the footprint boundary — a direction beyond Radius+Falloff
// is untouched (offset 0), so the plateau is local, not global.
TEST(TerrainRegionBake, SphereFlattenTargetHeightModeAndFootprintBoundary)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle handle = CreateBakedTerrain(svc);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, handle);

    Components::TerrainPlanetRelief relief{};
    relief.Amplitude = 120.0f;
    relief.Frequency = 6.0f;
    relief.Octaves = 3u;
    world.AddComponentImmediate<Components::TerrainPlanetRelief>(planetE, relief);

    constexpr float32 kPlanetRadius = 2000.0f;
    constexpr float32 kTargetHeight = 150.0f; // target radius = 2150
    const Dir3 dirN = Normalize3({-0.3f, 1.0f, 0.6f});
    // Place the entity ON the base sphere; the radial target comes from TargetHeight, not |pos|.
    const Dir3 pos = {dirN.x * kPlanetRadius, dirN.y * kPlanetRadius, dirN.z * kPlanetRadius};
    constexpr float32 kRadius = 200.0f, kFalloff = 40.0f;
    CreateSphereFlattenModifier(world, pos, kRadius, kFalloff,
                                /*useEntityHeight*/ false, /*targetHeight*/ kTargetHeight);
    world.SwapLifecycleEvents();

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    auto reliefAt = [&](Dir3 d) {
        return CBTTerrain::PlanetRelief(d.x, d.y, d.z, relief.Amplitude, relief.Frequency,
                                        relief.Octaves);
    };

    // Centre: surface == planetRadius + TargetHeight (weight 1).
    const float32 centreSurface =
        kPlanetRadius + reliefAt(dirN) + LayerHeight(svc, planetE, dirN);
    EXPECT_NEAR(centreSurface, kPlanetRadius + kTargetHeight, 1.5f);

    // Just outside the footprint (angle > (Radius+Falloff)/R): untouched, offset ~ 0.
    const float32 outsideAngle = (kRadius + kFalloff) / kPlanetRadius + 0.02f;
    const Dir3 dOut = DirAtAngularOffset(dirN, outsideAngle, 0.0f);
    EXPECT_NEAR(LayerHeight(svc, planetE, dOut), 0.0f, 1e-3f)
        << "flatten leaked past its footprint";

    // The centre offset is substantial (the store was actually written toward the target).
    EXPECT_GT(std::abs(LayerHeight(svc, planetE, dirN)), 1.0f);
}

// Removing the last sphere modifier must re-derive its vacated footprint back to 0 (SET semantics),
// so the surface returns to the pure base relief — the sphere analogue of ModifierRemovalRestoresBase.
TEST(TerrainRegionBake, SphereFlattenRemovalRestoresBaseSurface)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle handle = CreateBakedTerrain(svc);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, handle);

    const Dir3 dirN = Normalize3({0.2f, 0.9f, -0.4f});
    const Dir3 pos = {dirN.x * 2200.0f, dirN.y * 2200.0f, dirN.z * 2200.0f};
    const ECS::EntityHandle modE = CreateSphereFlattenModifier(world, pos, 250.0f, 50.0f, true, 0.0f);
    world.SwapLifecycleEvents();

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // bake the flatten
    EXPECT_GT(std::abs(LayerHeight(svc, planetE, dirN)), 1.0f)
        << "the flatten must have written the sculpt at its centre";

    world.DestroyEntityImmediate(modE);
    world.SwapLifecycleEvents(); // surface Removed<T>
    system.Update(world, 1.0f / 60.0f); // re-derive the vacated footprint to 0

    EXPECT_NEAR(LayerHeight(svc, planetE, dirN), 0.0f, 1e-3f)
        << "removing the flatten must restore the base relief surface (offset 0)";
}

// Stamp with no mask is the documented flat-white disc: a uniform HeightScale raise (Add) or drop
// (Subtract) across the footprint, additive over the relief. No texture asset needed.
TEST(TerrainRegionBake, SphereStampFlatWhiteDiscAddSubtract)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle handle = CreateBakedTerrain(svc);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, handle);

    const Dir3 dirN = Normalize3({0.5f, 0.5f, 0.7f});
    const Dir3 pos = {dirN.x * 2000.0f, dirN.y * 2000.0f, dirN.z * 2000.0f};
    constexpr float32 kStampHeight = 40.0f, kRadius = 250.0f, kFalloff = 50.0f;

    // Add: the centre offset is +HeightScale (weight 1, flat-white mask == 1).
    const ECS::EntityHandle addE = CreateSphereStampModifier(
        world, pos, kRadius, kFalloff, kStampHeight, Components::TerrainModifierBlend::Add);
    world.SwapLifecycleEvents();
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(LayerHeight(svc, planetE, dirN), kStampHeight, 1.0f);
    // Beyond the footprint: untouched.
    const Dir3 dOut = DirAtAngularOffset(dirN, (kRadius + kFalloff) / 2000.0f + 0.02f, 0.0f);
    EXPECT_NEAR(LayerHeight(svc, planetE, dOut), 0.0f, 1e-3f);

    // Subtract: the same disc, negated. Destroy + recreate share one lifecycle swap so the bake
    // sees both the Removed (old Add) and Added (new Subtract) in one gather.
    world.DestroyEntityImmediate(addE);
    CreateSphereStampModifier(world, pos, kRadius, kFalloff, kStampHeight,
                              Components::TerrainModifierBlend::Subtract);
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(LayerHeight(svc, planetE, dirN), -kStampHeight, 1.0f);
}

TEST(TerrainRegionBake, SphereNonHeightEffectsDoNotCreateFlattenPlacements)
{
    ScopedTerrainService scoped;
    auto& service = TerrainService::Get();
    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, CreateBakedTerrain(service));

    const Dir3 direction = Normalize3({0.5f, 0.5f, 0.7f});
    const Dir3 position = {direction.x * 2000.0f, direction.y * 2000.0f, direction.z * 2000.0f};
    constexpr float32 kStampHeight = 40.0f;
    const auto modifier = CreateSphereStampModifier(
        world, position, 250.0f, 50.0f, kStampHeight, Components::TerrainModifierBlend::Add);
    world.AddComponentImmediate<Components::TerrainSurfaceRulesEffect>(modifier, Components::TerrainSurfaceRulesEffect{});
    world.AddComponentImmediate<Components::TerrainGroundClaimEffect>(modifier, {});
    world.AddComponentImmediate<Components::TerrainGrassEffect>(modifier, {});
    world.SwapLifecycleEvents();

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    EXPECT_NEAR(LayerHeight(service, planetE, direction),
                kStampHeight, 1.0f);
}

// Planet-grass gate oracle. TerrainExtractionSystem sources a terrain's grass params only when the
// domain supports the planar placement compute; a spherical planet would otherwise get blades rooted
// on a flat XZ grid, floating off its curved surface (grass in outer space). The
// production gate is `TerrainGrassSupportsDomain(domain) ? grassComp : nullptr`; this locks that
// policy so a future edit cannot silently re-enable planar grass on a sphere without dealing with
// radial placement. The regression half (planar keeps grass) rides the same predicate.
TEST(TerrainGrassGate, SphericalDomainSourcesNoGrassPlanarUnchanged)
{
    EXPECT_TRUE(Components::TerrainGrassSupportsDomain(Components::TerrainDomain::Planar));
    EXPECT_FALSE(Components::TerrainGrassSupportsDomain(Components::TerrainDomain::Spherical));

    // Mirror the extraction gate expression exactly (same selection the system performs), so the
    // oracle fails if the gate is removed or the predicate flips.
    Components::TerrainGrass grass{};

    const Components::TerrainGrass* planarSourced =
        Components::TerrainGrassSupportsDomain(Components::TerrainDomain::Planar) ? &grass : nullptr;
    const Components::TerrainGrass* sphericalSourced =
        Components::TerrainGrassSupportsDomain(Components::TerrainDomain::Spherical) ? &grass : nullptr;

    EXPECT_EQ(planarSourced, &grass) << "planar terrain must keep its grass (regression untouched)";
    EXPECT_EQ(sphericalSourced, nullptr) << "spherical terrain must source no grass (no floaters)";
}

// ---------------------------------------------------------------------------------------------
// The planet's modifier layer. These oracles run the system path (gather -> state hash ->
// BakeSphereModifiers -> TerrainService::WritePlanetModifierLayer) and read the layers back by
// direction.
// ---------------------------------------------------------------------------------------------

// A circular flatten bakes into the modifier layer and never into the sculpt layer, and the surface
// it makes is the pad at the target radius: the relief the layer cancels is sampled on the lattice,
// so the pad holds the target to the bilinear error of the relief over the write level's spacing.
TEST(TerrainRegionBake, ModifierFlattenLevelsThePadOnTheModifierLayer)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle handle = CreateBakedTerrain(svc);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, handle); // PlanetRadius = 2000

    Components::TerrainPlanetRelief relief{};
    relief.Amplitude = 200.0f;
    relief.Frequency = 6.0f;
    relief.Octaves = 3u;
    world.AddComponentImmediate<Components::TerrainPlanetRelief>(planetE, relief);

    constexpr float32 kPlanetRadius = 2000.0f;
    constexpr float32 kTargetRadius = 2200.0f;
    const Dir3 dirN = Normalize3({1.0f, 0.7f, 0.4f});
    const Dir3 pos = {dirN.x * kTargetRadius, dirN.y * kTargetRadius, dirN.z * kTargetRadius};
    CreateSphereFlattenModifier(world, pos, /*radius*/ 250.0f, /*falloff*/ 50.0f,
                                /*useEntityHeight*/ true, /*targetHeight*/ 0.0f);
    world.SwapLifecycleEvents();

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    EXPECT_GT(svc.PlanetLayerVersion(), 0u) << "the bake must record a layer change";
    const TerrainService::PlanetPageOverlay* overlay = svc.FindPlanetPageOverlay(planetE);
    ASSERT_TRUE(overlay && overlay->Modifiers) << "the flatten must bake into the modifier layer";
    EXPECT_EQ(overlay->Layer, nullptr) << "a modifier bake must not write the sculpt layer";

    // The pages under the pad are rewritten: the overlay names the samples around its center.
    const PageStreaming::PageFacePoint center =
        PageStreaming::EqualAngleFacePointOf(Mathematics::Vector3F64(Mathematics::Vector3(dirN.x, dirN.y, dirN.z)),
                                             TestPlanetFaceSamples());
    const std::optional<PageStreaming::PageSampleRect>& changed = overlay->Changed[center.Face];
    ASSERT_TRUE(changed.has_value()) << "the bake must name the face it changed";
    EXPECT_LE(changed->MinX, static_cast<uint32>(center.X));
    EXPECT_GE(changed->MaxX, static_cast<uint32>(center.X));
    EXPECT_LE(changed->MinZ, static_cast<uint32>(center.Z));
    EXPECT_GE(changed->MaxZ, static_cast<uint32>(center.Z));

    // Weight 1 inside the 250 m pad (0.1 rad = 200 m): the surface is the target.
    for (float32 a : {0.0f, 0.05f, 0.1f})
        for (float32 phi : {0.0f, 2.0f, 4.0f})
        {
            const Dir3 d = DirAtAngularOffset(dirN, a, phi);
            const float32 rel = CBTTerrain::PlanetRelief(d.x, d.y, d.z, relief.Amplitude, relief.Frequency,
                                                         relief.Octaves);
            EXPECT_NEAR(kPlanetRadius + rel + LayerHeight(svc, planetE, d), kTargetRadius, 0.05f)
                << "the pad must hold the target radius (a=" << a << " phi=" << phi << ")";
            if (a == 0.0f)
                break;
        }
}

// A Rectangle flatten at the north pole on an entity turned 30 degrees about +Y (the pole's up): the
// rectangle's long axis at yaw 0 is the frame's E1 (AnyTangent), and it turns with the entity. A point
// on the long axis turned the other way is past the half width and the falloff.
TEST(TerrainRegionBake, APlanetRectangleTurnsWithItsEntity)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle handle = CreateBakedTerrain(svc);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, handle); // PlanetRadius = 2000

    constexpr float32 kPlanetRadius = 2000.0f;
    const ECS::EntityHandle modE =
        CreateSphereFlattenModifier(world, {0.0f, 2100.0f, 0.0f}, 0.0f, /*falloff*/ 10.0f, true, 0.0f);
    auto* volume = world.GetComponentForWrite<Components::TerrainModifierVolume>(modE);
    volume->Shape = Components::TerrainVolumeShape::Rectangle;
    volume->RectHalfX = 200.0f;
    volume->RectHalfZ = 20.0f;
    const Mathematics::Quaternion turn =
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(0.0f, 1.0f, 0.0f), Mathematics::ToRadians(30.0f));
    world.GetComponentForWrite<Components::WorldTransform>(modE)->Basis =
        Components::Transform::FromTRS(Mathematics::WorldPosition{}, turn, Mathematics::Vector3(1.0f, 1.0f, 1.0f)).Basis;
    world.SwapLifecycleEvents();

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    // 120 m along the surface from the pole: a point on one axis is 120 x sin 60 = 104 m from the other.
    const Mathematics::Vector3 up(0.0f, 1.0f, 0.0f);
    const Mathematics::Vector3 baseAxis = CBTTerrain::AnyTangent(up);
    const float32 angle = 120.0f / kPlanetRadius;
    for (const float32 side : {-1.0f, 1.0f})
    {
        const Mathematics::Vector3 turned = up * std::cos(angle) + turn.Rotate(baseAxis * side) * std::sin(angle);
        const Mathematics::Vector3 otherWay =
            up * std::cos(angle) + turn.Conjugated().Rotate(baseAxis * side) * std::sin(angle);
        EXPECT_GT(std::abs(LayerHeight(svc, planetE, {turned.x, turned.y, turned.z})), 1.0f)
            << "a point on the entity's turned long axis is outside the baked rectangle";
        EXPECT_NEAR(LayerHeight(svc, planetE, {otherWay.x, otherWay.y, otherWay.z}), 0.0f, 1e-3f)
            << "a point on the long axis turned the other way is inside: the rectangle turns against its entity";
    }
}

// Create, move, property change and delete of a flatten each record a layer change and rewrite the
// values where the flatten was and where it is: a moved flatten leaves nothing at its old place, a
// smaller one leaves nothing past its new footprint.
TEST(TerrainRegionBake, ModifierLifecycleEditsRewriteTheModifierLayer)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle handle = CreateBakedTerrain(svc);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, handle);

    const Dir3 dirN = Normalize3({0.3f, 1.0f, -0.2f});
    const Dir3 dirMoved = Normalize3({0.5f, 1.0f, -0.2f});
    const Dir3 pos = {dirN.x * 2100.0f, dirN.y * 2100.0f, dirN.z * 2100.0f};
    TerrainModifierSystem system;

    // CREATE.
    uint64 v = svc.PlanetLayerVersion();
    const ECS::EntityHandle modE = CreateSphereFlattenModifier(world, pos, 200.0f, 40.0f, true, 0.0f);
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_GT(svc.PlanetLayerVersion(), v) << "create";
    EXPECT_GT(std::abs(LayerHeight(svc, planetE, dirN)), 1.0f) << "create must write the flatten";

    // MOVE (a tangential shift of about 0.17 rad: new footprint, same radius).
    v = svc.PlanetLayerVersion();
    {
        auto* xf = world.GetComponentForWrite<Components::WorldTransform>(modE);
        ASSERT_NE(xf, nullptr);
        xf->Position.X = dirMoved.x * 2100.0f;
        xf->Position.Y = dirMoved.y * 2100.0f;
        xf->Position.Z = dirMoved.z * 2100.0f;
    }
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_GT(svc.PlanetLayerVersion(), v) << "move";
    EXPECT_NEAR(LayerHeight(svc, planetE, dirN), 0.0f, 1e-3f) << "move must clear the old place";
    EXPECT_GT(std::abs(LayerHeight(svc, planetE, dirMoved)), 1.0f) << "move must write the new place";

    // PROPERTY (radius 200 m -> 120 m: footprint 240 m -> 160 m, 0.12 rad -> 0.08 rad).
    const Dir3 dirRim = DirAtAngularOffset(dirMoved, 0.09f, 1.0f);
    ASSERT_GT(std::abs(LayerHeight(svc, planetE, dirRim)), 1.0f) << "test not discriminating at the rim";
    v = svc.PlanetLayerVersion();
    world.GetComponentForWrite<Components::TerrainModifierVolume>(modE)->Radius = 120.0f;
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_GT(svc.PlanetLayerVersion(), v) << "property change";
    EXPECT_NEAR(LayerHeight(svc, planetE, dirRim), 0.0f, 1e-3f) << "a smaller flatten must clear its old rim";

    // DELETE.
    v = svc.PlanetLayerVersion();
    world.DestroyEntityImmediate(modE);
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_GT(svc.PlanetLayerVersion(), v) << "delete";
    EXPECT_NEAR(LayerHeight(svc, planetE, dirMoved), 0.0f, 1e-3f) << "delete must clear the flatten";
}

// Seventeen separate flattens all bake (the layer has no count limit), and every pad holds its
// target radius.
TEST(TerrainRegionBake, ModifierFlattensAllBakeWithoutACountLimit)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle handle = CreateBakedTerrain(svc);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, handle);

    constexpr uint32 kCount = 17u;
    constexpr float32 kTargetRadius = 2150.0f;
    std::vector<Dir3> dirs;
    for (uint32 i = 0; i < kCount; ++i)
    {
        // Separate directions on the upper hemisphere: radius + falloff = 130 m = 0.065 rad at
        // R = 2000; the spacing is at least 0.3 rad.
        const float32 phi = 6.2831853f * static_cast<float32>(i) / static_cast<float32>(kCount);
        const float32 tilt = 0.5f + 0.3f * static_cast<float32>(i % 3);
        const Dir3 d = Normalize3({std::cos(phi), 1.2f + tilt, std::sin(phi)});
        dirs.push_back(d);
        CreateSphereFlattenModifier(world, {d.x * kTargetRadius, d.y * kTargetRadius, d.z * kTargetRadius},
                                    100.0f, 30.0f, true, 0.0f);
    }
    world.SwapLifecycleEvents();

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    const Components::TerrainPlanetRelief relief{};
    for (const Dir3& d : dirs)
    {
        const float32 rel = CBTTerrain::PlanetRelief(d.x, d.y, d.z, relief.Amplitude, relief.Frequency,
                                                     relief.Octaves);
        EXPECT_NEAR(2000.0f + rel + LayerHeight(svc, planetE, d), kTargetRadius, 0.05f)
            << "every pad must hold its target radius";
    }
}

// A region bake replaces the values of the footprints it bakes: a falloff changed and changed back
// gives the heights of the first bake again, where a bake that adds would hold the sum of all three.
TEST(TerrainRegionBake, ModifierRegionBakeAgainGivesTheSameHeights)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, CreateBakedTerrain(svc));

    const Dir3 dirN = Normalize3({0.5f, 0.5f, 0.7f});
    const ECS::EntityHandle modE =
        CreateSphereStampModifier(world, {dirN.x * 2000.0f, dirN.y * 2000.0f, dirN.z * 2000.0f}, 250.0f, 50.0f,
                                  4.0f, Components::TerrainModifierBlend::Add);
    world.SwapLifecycleEvents();
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    std::vector<Dir3> fan;
    std::vector<float32> first;
    for (float32 a : {0.0f, 0.1f, 0.13f, 0.145f})
        for (float32 phi : {0.0f, 2.0f, 4.0f})
        {
            fan.push_back(DirAtAngularOffset(dirN, a, phi));
            first.push_back(LayerHeight(svc, planetE, fan.back()));
        }
    ASSERT_GT(first.front(), 1.0f) << "the stamp must write its center";

    for (float32 falloff : {80.0f, 50.0f})
    {
        world.GetComponentForWrite<Components::TerrainModifierVolume>(modE)->Falloff = falloff;
        world.SwapLifecycleEvents();
        system.Update(world, 1.0f / 60.0f);
    }
    for (std::size_t i = 0; i < fan.size(); ++i)
        EXPECT_NEAR(LayerHeight(svc, planetE, fan[i]), first[i], 1e-5f) << "sample " << i;
}

// The P-600 landing site (P-600.scene: radius 600 km, relief 4000 m, 2 samples a meter, the landing
// eye over +Y): a 100 m flatten pad levels the surface to its target within 5 cm inside the pad and
// leaves the relief alone past its footprint. The old sculpt store held 57.5 m a texel there.
TEST(TerrainRegionBake, ModifierFlattenPadHoldsItsShapeAtTheP600LandingSite)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, CreateBakedTerrain(svc));
    constexpr float32 kPlanetRadius = 600000.0f;
    world.GetComponentForWrite<Components::Terrain>(planetE)->PlanetRadius = kPlanetRadius;
    Components::TerrainPlanetRelief relief{};
    relief.Amplitude = 4000.0f;
    relief.Frequency = 6.0f;
    relief.Octaves = 4u;
    world.AddComponentImmediate<Components::TerrainPlanetRelief>(planetE, relief);

    constexpr float32 kTargetHeight = -600.0f; // the relief under the landing eye is -602.18 m
    constexpr float32 kRadius = 100.0f, kFalloff = 25.0f;
    const Dir3 dirN = {0.0f, 1.0f, 0.0f};
    CreateSphereFlattenModifier(world, {0.0f, kPlanetRadius + kTargetHeight, 0.0f}, kRadius, kFalloff,
                                /*useEntityHeight*/ false, kTargetHeight);
    world.SwapLifecycleEvents();
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    // Heights above the planet radius: the relief plus the layers.
    auto heightAt = [&](Dir3 d) {
        return CBTTerrain::PlanetRelief(d.x, d.y, d.z, relief.Amplitude, relief.Frequency, relief.Octaves) +
               LayerHeight(svc, planetE, d);
    };
    for (float32 meters : {0.0f, 40.0f, 90.0f})
        for (float32 phi : {0.0f, 1.5f, 3.0f, 4.5f})
        {
            EXPECT_NEAR(heightAt(DirAtAngularOffset(dirN, meters / kPlanetRadius, phi)), kTargetHeight, 0.05f)
                << "inside the pad at " << meters << " m, phi " << phi;
            if (meters == 0.0f)
                break;
        }
    for (float32 phi : {0.0f, 1.5f, 3.0f, 4.5f})
        EXPECT_NEAR(LayerHeight(svc, planetE, DirAtAngularOffset(dirN, (kRadius + kFalloff + 5.0f) / kPlanetRadius, phi)),
                    0.0f, 1e-3f)
            << "past the footprint, phi " << phi;
}

// A sculpt dab adds to a modifier flatten, and the stroke's undo restores the sculpt layer alone: a
// flatten changed after the stroke keeps its new values through the undo.
TEST(TerrainRegionBake, SculptDabAddsToAModifierFlattenAndItsUndoKeepsTheModifier)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, CreateBakedTerrain(svc));
    const Dir3 dirN = Normalize3({1.0f, 0.4f, 0.3f});
    const ECS::EntityHandle modE =
        CreateSphereFlattenModifier(world, {dirN.x * 2000.0f, dirN.y * 2000.0f, dirN.z * 2000.0f}, 200.0f, 40.0f,
                                    /*useEntityHeight*/ false, /*targetHeight*/ 10.0f);
    world.SwapLifecycleEvents();
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    const float32 flatten = LayerHeight(svc, planetE, dirN);

    const uint32 faceSamples = TestPlanetFaceSamples();
    const PlanetSculptDab dab(Mathematics::Vector3(dirN.x, dirN.y, dirN.z), 50.0f / 2000.0f, 5.0f);
    svc.BeginPlanetSculptStroke(planetE, faceSamples);
    svc.ApplyPlanetSculptDab(planetE, faceSamples, dab);
    const std::vector<PageStreaming::HeightPageLayerPage> before = svc.TakePlanetSculptStroke(planetE);
    ASSERT_FALSE(before.empty());
    EXPECT_NEAR(LayerHeight(svc, planetE, dirN), flatten + 5.0f, 1e-2f) << "the dab must add to the flatten";

    // The flatten target moves 20 m up after the stroke.
    world.GetComponentForWrite<Components::TerrainFlattenEffect>(modE)->TargetHeight = 30.0f;
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_NEAR(LayerHeight(svc, planetE, dirN), flatten + 25.0f, 1e-2f);

    svc.RestorePlanetSculptPages(planetE, before);
    EXPECT_NEAR(LayerHeight(svc, planetE, dirN), flatten + 20.0f, 1e-3f)
        << "the undo must remove the dab and keep the flatten's new values";
}

// DERIVED-WHEN-CHANGED oracle for the planet's base relief (part A: the terrain-state hash).
// A Flatten volume bakes the OFFSET that cancels the relief under it, so the composed surface
// sits at the target radius. That offset is derived from the relief — when the Inspector's
// "Planet Relief" Amplitude moves, the offset must be re-derived, exactly the way dragging
// "Planet Radius" three rows above already re-bakes.
//
// Failure mode it pins: the pad keeps the offset that cancelled the OLD relief, so it acquires a
// bulge shaped like (old relief - new relief) — flat no longer, and at the wrong radius.
TEST(TerrainRegionBake, SphereReliefEditReDerivesFlattenAgainstNewRelief)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const TerrainHandle handle = CreateBakedTerrain(svc);
    const ECS::EntityHandle planetE = CreatePlanetEntity(world, handle); // PlanetRadius = 2000

    constexpr float32 kFrequency = 6.0f;
    constexpr uint32 kOctaves = 3u;
    constexpr float32 kAmplitudeBefore = 200.0f;
    constexpr float32 kAmplitudeAfter = 80.0f;

    Components::TerrainPlanetRelief relief{};
    relief.Amplitude = kAmplitudeBefore;
    relief.Frequency = kFrequency;
    relief.Octaves = kOctaves;
    world.AddComponentImmediate<Components::TerrainPlanetRelief>(planetE, relief);

    constexpr float32 kPlanetRadius = 2000.0f;
    const Dir3 dirN = Normalize3({1.0f, 0.7f, 0.4f});
    constexpr float32 kTargetRadius = 2200.0f;
    const Dir3 pos = {dirN.x * kTargetRadius, dirN.y * kTargetRadius, dirN.z * kTargetRadius};
    CreateSphereFlattenModifier(world, pos, /*radius*/ 250.0f, /*falloff*/ 50.0f,
                                /*useEntityHeight*/ true, /*targetHeight*/ 0.0f);
    world.SwapLifecycleEvents();

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f); // initial full sphere bake against amplitude 200
    const uint64 versionAfterFirstBake = svc.PlanetLayerVersion();
    ASSERT_GT(versionAfterFirstBake, 0u) << "the flatten bake must produce a sphere sculpt";

    // A quiescent scene must stay quiescent, so "the version moved" below means the EDIT moved it.
    system.Update(world, 1.0f / 60.0f);
    ASSERT_EQ(svc.PlanetLayerVersion(), versionAfterFirstBake)
        << "an idle tick re-baked — the oracle below is not discriminating";

    // The edit: drag Amplitude in the Planet Relief inspector section.
    {
        auto* r = world.GetComponentForWrite<Components::TerrainPlanetRelief>(planetE);
        ASSERT_NE(r, nullptr);
        r->Amplitude = kAmplitudeAfter;
    }

    system.Update(world, 1.0f / 60.0f); // must wake the gather AND move the state hash

    EXPECT_GT(svc.PlanetLayerVersion(), versionAfterFirstBake)
        << "a relief edit did not re-bake the sphere: the terrain-state hash never moved, so the "
           "flatten still emits the offset that cancelled the OLD relief";

    auto reliefAt = [&](Dir3 d, float32 amplitude) {
        return CBTTerrain::PlanetRelief(d.x, d.y, d.z, amplitude, kFrequency, kOctaves);
    };
    // The composed surface the renderer draws NOW: base + the NEW relief + the baked offset.
    auto surfaceRadiusAt = [&](Dir3 d) {
        return kPlanetRadius + reliefAt(d, kAmplitudeAfter)
               + LayerHeight(svc, planetE, d);
    };

    // Fan of directions strictly inside the footprint (Radius/R = 0.125 rad; sample <= 0.09).
    float32 surfMin = 1e30f, surfMax = -1e30f, surfSum = 0.0f;
    float32 deltaMin = 1e30f, deltaMax = -1e30f;
    int32 count = 0;
    for (float32 a : {0.0f, 0.03f, 0.06f, 0.09f})
        for (float32 phi : {0.0f, 1.57079633f, 3.14159265f, 4.71238898f})
        {
            const Dir3 d = DirAtAngularOffset(dirN, a, phi);
            const float32 s = surfaceRadiusAt(d);
            surfMin = std::min(surfMin, s);
            surfMax = std::max(surfMax, s);
            surfSum += s;
            // The bulge the stale bake would leave: (old relief - new relief) over the footprint.
            const float32 bulge = reliefAt(d, kAmplitudeBefore) - reliefAt(d, kAmplitudeAfter);
            deltaMin = std::min(deltaMin, bulge);
            deltaMax = std::max(deltaMax, bulge);
            ++count;
            if (a == 0.0f)
                break; // the centre is one point regardless of azimuth
        }
    const float32 surfSpread = surfMax - surfMin;
    const float32 surfMean = surfSum / static_cast<float32>(count);
    const float32 bulgeSpread = deltaMax - deltaMin;

    // Discrimination: a stale bake would visibly deform this footprint, so a flat result is a
    // real re-derivation and not an amplitude change too small to see.
    ASSERT_GT(bulgeSpread, 10.0f)
        << "test not discriminating: the amplitude change barely deforms the pad";

    // The pad is still flat, and still at the target radius, against the NEW relief.
    EXPECT_LT(surfSpread, std::max(1.5f, 0.15f * bulgeSpread))
        << "the pad bulged by (old relief - new relief): the flatten offset was never re-derived";
    EXPECT_NEAR(surfMean, kTargetRadius, std::max(1.5f, 0.15f * bulgeSpread))
        << "the pad no longer levels to its target radius after the relief edit";
}

// The reported inspector-vs-gizmo asymmetry, end to end. The viewport gizmo
// writes WorldTransform itself (SceneViewTransformTool's PreviewWorldTransform),
// so the modifier's column is stamped by that write and this system's
// Changed<WorldTransform> probe fires. The inspector writes only the local
// Transform and leaves WorldTransform to TransformHierarchySystem — which
// propagates through pointers cached at topology rebuild, outside any query
// visit, so the propagation has to issue the write-grant stamp itself.
//
// The modifier is parented so the hierarchy stays on its cached path, the
// path whose stamp this test pins.
TEST(TerrainRegionBake, ModifierMovedByLocalTransformEditRebakes)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    const TerrainHandle handle = CreateBakedTerrain(svc);
    auto* data = svc.GetTerrainData(handle);
    ASSERT_NE(data, nullptr);

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTerrainEntity(world, handle);

    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate<Components::Transform>(root, Components::Transform{});

    // Authored exactly as a scene entity is: modifier + local Transform +
    // Parent, and NO WorldTransform. The hierarchy derives that.
    const ECS::EntityHandle mod = world.CreateEntity();
    Components::TerrainModifierVolume vol{};
    vol.Shape = Components::TerrainVolumeShape::Circle;
    vol.Radius = 25.0f;
    vol.Falloff = 8.0f;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(mod, vol);

    Components::TerrainFlattenEffect flatten{};
    flatten.UseVolumeHeight = false;
    flatten.TargetHeight = 20.0f;
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(mod, flatten);
    world.AddComponentImmediate<Components::Transform>(
        mod,
        Components::Transform::FromTRS(GameEngine::Mathematics::WorldPosition{30.0, 0.0, 40.0},
                                       GameEngine::Mathematics::Quaternion{},
                                       GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
    Components::Parent parent{};
    parent.Entity = root;
    world.AddComponentImmediate<Components::Parent>(mod, parent);

    GameEngine::Engine::Renderer::TransformHierarchySystem hierarchy;
    TerrainModifierSystem system;
    constexpr float32 kDt = 1.0f / 60.0f;

    auto tick = [&] {
        hierarchy.Update(world, kDt);
        system.Update(world, kDt);
    };

    tick(); // WorldTransform derived, modifier baked at (30, 40)
    ASSERT_NE(world.GetComponent<Components::WorldTransform>(mod), nullptr)
        << "hierarchy did not derive a WorldTransform; the rest of the test is vacuous";

    // Settle to idle. Without this the final assertion would also pass on a
    // system that simply re-bakes every frame — the idle check below is what
    // makes HeightfieldVersion a discriminating signal rather than a clock.
    for (int i = 0; i < 4; ++i)
        tick();
    const uint64 idleVersion = data->HeightfieldVersion;
    ASSERT_GT(idleVersion, 0u) << "no initial bake happened";
    tick();
    ASSERT_EQ(data->HeightfieldVersion, idleVersion)
        << "the modifier system re-bakes while idle, so it cannot discriminate a real move";

    const auto topologyBuildsBeforeEdit = hierarchy.GetTopologyBuildCount();

    // The inspector's write: the local Transform, and nothing else. A data-only
    // component set — no archetype move, so no topology rebuild to stamp
    // everything on the way past.
    world.AddComponentImmediate<Components::Transform>(
        mod,
        Components::Transform::FromTRS(GameEngine::Mathematics::WorldPosition{-20.0, 0.0, -35.0},
                                       GameEngine::Mathematics::Quaternion{},
                                       GameEngine::Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
    tick();

    ASSERT_EQ(hierarchy.GetTopologyBuildCount(), topologyBuildsBeforeEdit)
        << "topology rebuilt: it stamps every chunk, so this run proves nothing";
    const auto* movedXf = world.GetComponent<Components::WorldTransform>(mod);
    ASSERT_NE(movedXf, nullptr);
    ASSERT_DOUBLE_EQ(movedXf->Position.X, -20.0)
        << "hierarchy never propagated the edit; the bake assertion below would be vacuous";

    EXPECT_GT(data->HeightfieldVersion, idleVersion)
        << "a modifier moved by a local Transform edit (the inspector path) did not re-bake";
}

namespace
{

// A tilted plane plus a paraboloid in meters, offset by the seed: no transcendental, so the value
// is exact on every platform.
class SeededPlaneParaboloid final : public ITerrainHeightFunction
{
public:
    explicit SeededPlaneParaboloid(const TerrainHeightFunctionContext& context)
        : m_Offset(static_cast<float32>(context.Seed))
    {
    }
    static float32 Height(float32 offset, float32 x, float32 z)
    {
        const float32 dx = x - 300.0f;
        const float32 dz = z - 200.0f;
        return offset + 20.0f + 0.05f * x + 0.03f * z + 1.0e-5f * (dx * dx + dz * dz);
    }
    void HeightRow(float32 z, std::span<const float32> x, float32, std::span<float32> outMeters) const override
    {
        for (std::size_t i = 0; i < x.size(); ++i)
            outMeters[i] = Height(m_Offset, x[i], z);
    }
    TerrainHeightRange HeightRange(float32, float32, float32, float32, float32) const override
    {
        return {0.0f, 200.0f};
    }

private:
    float32 m_Offset = 0.0f;
};

constexpr float32 kFunctionBand = 256.0f;

} // namespace

TEST(TerrainRegionBake, FunctionBaseRegionFillIsASubsetOfTheFullFill)
{
    TiledTerrainConfig config{};
    config.Base.Source = Components::TerrainBaseSource::Function;
    config.Base.HeightFunction = std::make_shared<RevocableTerrainHeightFunction>(
        std::make_unique<SeededPlaneParaboloid>(TerrainHeightFunctionContext{4u, 512.0f, 512.0f}));
    config.HeightScale = kFunctionBand;
    config.WorldSizeX = 512.0f;
    config.WorldSizeZ = 512.0f;

    // A 257-sample tile at 2 m spacing whose corner is 256 m from the terrain's corner along X.
    constexpr uint32 kDim = 257;
    constexpr float32 kTerrainX = -1000.0f;
    constexpr float32 kTerrainZ = 300.0f;
    Terrain::HeightfieldData full(kDim, kDim);
    FillTiledBaseRegion(full, config, kTerrainX, kTerrainZ, 0.0f, 0.0f, kTerrainX + 256.0f, kTerrainZ, 512.0f, 512.0f, 0, 0,
                        static_cast<int32>(kDim) - 1, static_cast<int32>(kDim) - 1, 0.0f);
    Terrain::HeightfieldData region(kDim, kDim, -1.0f);
    FillTiledBaseRegion(region, config, kTerrainX, kTerrainZ, 0.0f, 0.0f, kTerrainX + 256.0f, kTerrainZ, 512.0f, 512.0f, 40, 70,
                        90, 200, 0.0f);

    for (uint32 z = 0; z < kDim; ++z)
    {
        for (uint32 x = 0; x < kDim; ++x)
        {
            const bool inside = x >= 40u && x <= 90u && z >= 70u && z <= 200u;
            if (inside)
            {
                ASSERT_EQ(region.GetSample(x, z), full.GetSample(x, z)) << x << ", " << z;
            }
            else
            {
                ASSERT_EQ(region.GetSample(x, z), -1.0f) << "a region fill wrote outside its rectangle";
            }
        }
    }
    // Sample (10, 20) lies 256 + 20 m and 40 m from the terrain's corner: the closed form over the band.
    EXPECT_FLOAT_EQ(full.GetSample(10, 20), SeededPlaneParaboloid::Height(4.0f, 276.0f, 40.0f) / kFunctionBand);

    // Ground above the band keeps its height: the fill does not clamp.
    config.HeightScale = 16.0f;
    FillTiledBaseRegion(full, config, kTerrainX, kTerrainZ, 0.0f, 0.0f, kTerrainX + 256.0f, kTerrainZ, 512.0f, 512.0f, 10, 20,
                        10, 20, 0.0f);
    EXPECT_FLOAT_EQ(full.GetSample(10, 20), SeededPlaneParaboloid::Height(4.0f, 276.0f, 40.0f) / 16.0f);
    EXPECT_GT(full.GetSample(10, 20), 1.0f);
}

TEST(TerrainRegionBake, AFunctionBaseIsStaleAfterASeedOrHeightScaleChangeAndFlatWhenUnregistered)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    ASSERT_TRUE(RegisterTerrainHeightFunction(
        "RegionBakeTests.PlaneParaboloid", &MakeTerrainHeightFunction<SeededPlaneParaboloid>));

    Components::Terrain terrain{};
    terrain.BaseSource = Components::TerrainBaseSource::Function;
    std::strncpy(terrain.HeightFunction, "RegionBakeTests.PlaneParaboloid", sizeof(terrain.HeightFunction) - 1u);
    terrain.BaseSeed = 7u;
    terrain.SizeX = 512.0f;
    terrain.SizeZ = 512.0f;
    terrain.HeightScale = kFunctionBand;

    ASSERT_TRUE(svc.IsTiledTerrainBaseReady(terrain)) << "an inline build is ready at the first ask";
    const TiledTerrainConfig config = svc.BuildTiledTerrainConfig(terrain, "", std::nullopt);
    ASSERT_NE(config.Base.HeightFunction, nullptr);
    EXPECT_FALSE(svc.CompareTiledTerrainConfig(config, terrain, std::nullopt).BaseChanged);

    Components::Terrain reseeded = terrain;
    reseeded.BaseSeed = 8u;
    EXPECT_TRUE(svc.CompareTiledTerrainConfig(config, reseeded, std::nullopt).BaseChanged);
    Components::Terrain rescaled = terrain;
    rescaled.HeightScale = 2.0f * kFunctionBand;
    EXPECT_TRUE(svc.CompareTiledTerrainConfig(config, rescaled, std::nullopt).BaseChanged);
    Components::Terrain resized = terrain;
    resized.SizeX = 1024.0f;
    const TiledTerrainEdit resizedEdit = svc.CompareTiledTerrainConfig(config, resized, std::nullopt);
    EXPECT_TRUE(resizedEdit.SizeChanged && resizedEdit.BaseChanged) << "the function is built for the footprint";

    Components::Terrain unregistered = terrain;
    std::strncpy(unregistered.HeightFunction, "RegionBakeTests.NoModuleRegistersThis",
                 sizeof(unregistered.HeightFunction) - 1u);
    EXPECT_TRUE(svc.IsTiledTerrainBaseReady(unregistered));
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        EXPECT_EQ(svc.BuildTiledTerrainConfig(unregistered, "Island", std::nullopt).Base.HeightFunction, nullptr);
        Logger::Log::Flush();
    }
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("Terrain 'Island'"), std::string::npos) << warnings[0];
    EXPECT_NE(warnings[0].find("'RegionBakeTests.NoModuleRegistersThis'"), std::string::npos) << warnings[0];
}

// A Function base's height range is the ground that the function gives over the whole footprint, also after a height
// bake narrows the resident bound to the nominal band joined with the resident tile (#8913). The highest point is the
// far corner, a sample of the grid, so the range reaches it exactly; the function's declared bound (200 m) is looser.
TEST(TerrainHeightRange, AFunctionBaseKeepsItsFootprintRangeAfterAHeightBake)
{
    constexpr float32 kFunctionHeightScale = 100.0f;
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    TiledTerrainBase base;
    base.Source = Components::TerrainBaseSource::Function;
    base.HeightFunction = std::make_shared<RevocableTerrainHeightFunction>(
        std::make_unique<SeededPlaneParaboloid>(TerrainHeightFunctionContext{4u, 2.0f * kTiledTileWorld, kTiledTileWorld}));
    TiledTerrainConfig cfg = MakeBaseTestTiledConfig(std::move(base));
    cfg.HeightScale = kFunctionHeightScale;
    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    TerrainTests::PlaceTiledTerrainCorner(*tiled, kBaseTerrainOriginX, kBaseTerrainOriginZ);
    svc.LoadTile(handle, TileCoord{0, 0})->LodState = TileLodState::Full;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    const auto terrainEntity = CreateTiledTerrainEntity(world, handle, 2);
    auto* terrain = world.GetComponentForWrite<Components::Terrain>(terrainEntity);
    terrain->HeightScale = kFunctionHeightScale;
    terrain->BaseSource = Components::TerrainBaseSource::Function;
    auto* terrainXf = world.GetComponentForWrite<Components::WorldTransform>(terrainEntity);
    terrainXf->Position.X = kBaseTerrainOriginX + kTiledTileWorld;
    terrainXf->Position.Z = kBaseTerrainOriginZ + 0.5f * kTiledTileWorld;
    CreateFlattenModifier(world, kBaseTerrainOriginX + 0.5f * kTiledTileWorld,
                          kBaseTerrainOriginZ + 0.5f * kTiledTileWorld, 20.0f);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    ASSERT_LT(tiled->CachedGlobalMaxH * kFunctionHeightScale, 200.0f - 1.0f)
        << "the bake kept the footprint range in the resident bound, so this test proves nothing";

    const TerrainHeightRangeMeters range = svc.GetHeightRangeMeters(*terrain, std::nullopt);
    EXPECT_FLOAT_EQ(range.Min, 0.0f);
    EXPECT_NEAR(range.Max, SeededPlaneParaboloid::Height(4.0f, 2.0f * kTiledTileWorld, kTiledTileWorld), 1.0e-3f)
        << "the range is not the ground that the function gives over the footprint";
}

namespace
{

// x meters below 3 m, NaN from 3 m on.
class NotFiniteFromThreeMeters final : public ITerrainHeightFunction
{
public:
    void HeightRow(float32, std::span<const float32> x, float32, std::span<float32> outMeters) const override
    {
        for (std::size_t i = 0; i < x.size(); ++i)
            outMeters[i] = x[i] < 3.0f ? x[i] : std::numeric_limits<float32>::quiet_NaN();
    }
    TerrainHeightRange HeightRange(float32, float32, float32, float32, float32) const override
    {
        return {};
    }
};

} // namespace

TEST(TerrainRegionBake, AFunctionRowWithANonFiniteHeightIsEmptyAndWarnsOncePerTerrainAndFunction)
{
    const RevocableTerrainHeightFunction function(std::make_unique<NotFiniteFromThreeMeters>());
    const FunctionBaseNames island{"RegionBakeTests.Island", "RegionBakeTests.NotFinite"};
    const float32 x[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    float32 out[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);

    EXPECT_EQ(FillFunctionBaseRow(function, island, 5.0f, x, 0.0f, kFunctionBand, out), FunctionBaseRowFill::NonFinite);
    for (const float32 sample : out)
        EXPECT_EQ(sample, 0.0f);
    EXPECT_EQ(FillFunctionBaseRow(function, island, 6.0f, x, 0.0f, kFunctionBand, out), FunctionBaseRowFill::NonFinite);
    Logger::Log::Flush();
    ASSERT_EQ(warnings.size(), 1u) << "one warning per terrain and function";
    EXPECT_NE(warnings[0].find("Terrain 'RegionBakeTests.Island'"), std::string::npos) << warnings[0];
    EXPECT_NE(warnings[0].find("'RegionBakeTests.NotFinite'"), std::string::npos) << warnings[0];
    EXPECT_NE(warnings[0].find("(3, 5)"), std::string::npos) << "the first non-finite sample: " << warnings[0];

    const FunctionBaseNames canyon{"RegionBakeTests.Canyon", "RegionBakeTests.NotFinite"};
    EXPECT_EQ(FillFunctionBaseRow(function, canyon, 5.0f, x, 0.0f, kFunctionBand, out), FunctionBaseRowFill::NonFinite);
    Logger::Log::Flush();
    EXPECT_EQ(warnings.size(), 2u) << "another terrain on the function warns once";

    EXPECT_EQ(FillFunctionBaseRow(function, island, 5.0f, x, 0.0f, 0.0f, out), FunctionBaseRowFill::NoHeightBand);
    const float32 finite[2] = {0.0f, 2.0f};
    float32 finiteOut[2] = {};
    EXPECT_EQ(FillFunctionBaseRow(function, island, 5.0f, finite, 0.0f, 2.0f, finiteOut), FunctionBaseRowFill::Filled);
    EXPECT_EQ(finiteOut[1], 1.0f);
}

// #6606: the relief of a generated terrain is a Noise effect in Generated mode on a Global volume.
namespace
{
// A 2048 m square terrain at 1 sample per meter: tiled, with a Flat base.
Components::Terrain MakeGeneratedNoiseTerrain()
{
    Components::Terrain terrain;
    terrain.SizeX = 2.0f * kTiledTileWorld;
    terrain.SizeZ = 2.0f * kTiledTileWorld;
    terrain.HeightScale = kTiledHeightScale;
    terrain.SamplesPerMeter = 1.0f;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;
    return terrain;
}

// A volume of `shape` at the origin with one Noise effect in Generated mode at `preset`.
ECS::EntityHandle CreateGeneratedNoiseVolume(ECS::World& world, Components::TerrainVolumeShape shape,
                                             Components::TerrainNoisePreset preset)
{
    auto e = world.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = shape;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(e, volume);
    Components::TerrainNoiseEffect noise{};
    noise.Mode = Components::TerrainNoiseMode::Generated;
    noise.Preset = preset;
    world.AddComponentImmediate<Components::TerrainNoiseEffect>(e, noise);
    world.AddComponentImmediate<Components::WorldTransform>(e, Components::WorldTransform{});
    return e;
}
} // namespace

// The pages of a Flat terrain under a Global Generated noise hold the heights the Procedural Noise base
// gave at the same lattice and preset: the stack of the terrain's size, at level 0 and at a coarse level
// where the band limit drops the fine octaves.
TEST(TerrainRegionBake, AGlobalGeneratedNoiseFillsThePagesOfTheBaseNoise)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    ECS::World world;
    CreateGeneratedNoiseVolume(world, Components::TerrainVolumeShape::Global, Components::TerrainNoisePreset::Rugged);
    const std::optional<GeneratedNoiseRelief> relief = ResolveGeneratedNoiseRelief(world);
    ASSERT_EQ(relief, GeneratedNoiseRelief{Components::TerrainNoisePreset::Rugged});

    const Components::Terrain terrain = MakeGeneratedNoiseTerrain();
    const TiledTerrainConfig cfg = svc.BuildTiledTerrainConfig(terrain, "", relief);
    const Terrain::TerrainNoiseStack baseNoise =
        Terrain::TerrainNoiseStack::ForTerrainSize(terrain.SizeX, Terrain::TerrainNoiseStack::kRuggedGain);
    ASSERT_TRUE(cfg.Base.Noise.has_value()) << "the Generated noise does not reach the base";
    EXPECT_EQ(*cfg.Base.Noise, baseNoise);

    const TiledTerrainHandle handle = svc.CreateTiledTerrain(cfg);
    const TiledTerrainData* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    const PageStreaming::GeneratedHeightLattice lattice = MakeGeneratedHeightLattice(*tiled);
    ASSERT_EQ(lattice.Source, PageStreaming::GeneratedHeightSource::Noise);
    PageStreaming::GeneratedHeightLattice baseLattice = lattice;
    baseLattice.Noise = baseNoise;
    const PageStreaming::GeneratedHeightPageProvider provider(lattice);
    const PageStreaming::GeneratedHeightPageProvider baseProvider(baseLattice);
    ASSERT_GT(provider.Levels().size(), 3u);

    std::vector<float32> page(PageStreaming::kPageStrideSamples * PageStreaming::kPageStrideSamples);
    std::vector<float32> basePage(page.size());
    for (const uint8 level : {uint8{0}, uint8{3}})
    {
        const PageStreaming::PageAddress address{0, level, 0, 0};
        ASSERT_TRUE(provider.FillPage(address, page));
        ASSERT_TRUE(baseProvider.FillPage(address, basePage));
        EXPECT_EQ(page, basePage) << "level " << static_cast<int>(level);
        EXPECT_NE(*std::max_element(page.begin(), page.end()), *std::min_element(page.begin(), page.end()))
            << "level " << static_cast<int>(level) << " holds no relief";
    }
    svc.DestroyTiledTerrain(handle);
}

// The volume's Weight multiplies the Generated noise relief: at Weight 0.5 each page sample is half the
// sample at Weight 1, at level 0 and at a coarse level.
TEST(TerrainRegionBake, TheWeightOfAGeneratedNoiseVolumeScalesTheRelief)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    ECS::World world;
    const ECS::EntityHandle e =
        CreateGeneratedNoiseVolume(world, Components::TerrainVolumeShape::Global, Components::TerrainNoisePreset::Rolling);
    world.GetComponentForWrite<Components::TerrainModifierVolume>(e)->Weight = 0.5f;
    const std::optional<GeneratedNoiseRelief> half = ResolveGeneratedNoiseRelief(world);
    ASSERT_EQ(half, (GeneratedNoiseRelief{Components::TerrainNoisePreset::Rolling, 0.5f}));

    const Components::Terrain terrain = MakeGeneratedNoiseTerrain();
    const TiledTerrainHandle halfHandle = svc.CreateTiledTerrain(svc.BuildTiledTerrainConfig(terrain, "", half));
    const TiledTerrainHandle fullHandle = svc.CreateTiledTerrain(
        svc.BuildTiledTerrainConfig(terrain, "", GeneratedNoiseRelief{Components::TerrainNoisePreset::Rolling}));
    const TiledTerrainData* halfTiled = svc.GetTiledTerrainData(halfHandle);
    const TiledTerrainData* fullTiled = svc.GetTiledTerrainData(fullHandle);
    ASSERT_NE(halfTiled, nullptr);
    ASSERT_NE(fullTiled, nullptr);
    const PageStreaming::GeneratedHeightPageProvider halfProvider(MakeGeneratedHeightLattice(*halfTiled));
    const PageStreaming::GeneratedHeightPageProvider fullProvider(MakeGeneratedHeightLattice(*fullTiled));

    std::vector<float32> halfPage(PageStreaming::kPageStrideSamples * PageStreaming::kPageStrideSamples);
    std::vector<float32> fullPage(halfPage.size());
    for (const uint8 level : {uint8{0}, uint8{3}})
    {
        const PageStreaming::PageAddress address{0, level, 0, 0};
        ASSERT_TRUE(halfProvider.FillPage(address, halfPage));
        ASSERT_TRUE(fullProvider.FillPage(address, fullPage));
        std::size_t unscaled = 0;
        for (std::size_t i = 0; i < halfPage.size(); ++i)
            unscaled += halfPage[i] != 0.5f * fullPage[i] ? 1u : 0u;
        EXPECT_EQ(unscaled, 0u) << "level " << static_cast<int>(level) << ": samples not half of Weight 1";
        EXPECT_NE(*std::max_element(fullPage.begin(), fullPage.end()), *std::min_element(fullPage.begin(), fullPage.end()))
            << "level " << static_cast<int>(level) << " holds no relief";
    }
    svc.DestroyTiledTerrain(halfHandle);
    svc.DestroyTiledTerrain(fullHandle);
}

// A Weight edit under a Generated noise changes the base and the generated pages' identity: the terrain
// re-provisions and keeps no page of the old Weight.
TEST(TerrainRegionBake, AWeightEditOfAGeneratedNoiseChangesTheBaseAndThePageIdentity)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const Components::Terrain terrain = MakeGeneratedNoiseTerrain();
    const GeneratedNoiseRelief full{Components::TerrainNoisePreset::Rolling};
    const GeneratedNoiseRelief half{Components::TerrainNoisePreset::Rolling, 0.5f};
    const TiledTerrainConfig fullConfig = svc.BuildTiledTerrainConfig(terrain, "", full);
    EXPECT_FALSE(svc.CompareTiledTerrainConfig(fullConfig, terrain, full).BaseChanged);
    EXPECT_TRUE(svc.CompareTiledTerrainConfig(fullConfig, terrain, half).BaseChanged)
        << "a Weight edit does not re-provision the terrain";

    const TiledTerrainHandle fullHandle = svc.CreateTiledTerrain(fullConfig);
    const TiledTerrainHandle halfHandle = svc.CreateTiledTerrain(svc.BuildTiledTerrainConfig(terrain, "", half));
    const TiledTerrainData* fullTiled = svc.GetTiledTerrainData(fullHandle);
    const TiledTerrainData* halfTiled = svc.GetTiledTerrainData(halfHandle);
    ASSERT_NE(fullTiled, nullptr);
    ASSERT_NE(halfTiled, nullptr);
    EXPECT_NE(GeneratedHeightIdentity(MakeGeneratedHeightLattice(*fullTiled)),
              GeneratedHeightIdentity(MakeGeneratedHeightLattice(*halfTiled)))
        << "pages of the old Weight stay cached";
    svc.DestroyTiledTerrain(fullHandle);
    svc.DestroyTiledTerrain(halfHandle);
}

// A Generated noise is read only on a Global volume over a Flat base; elsewhere it adds nothing.
TEST(TerrainRegionBake, AGeneratedNoiseOutsideAGlobalVolumeOrOverANonFlatBaseIsNotTheBase)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    ECS::World world;
    CreateGeneratedNoiseVolume(world, Components::TerrainVolumeShape::Circle, Components::TerrainNoisePreset::Rolling);
    EXPECT_EQ(ResolveGeneratedNoiseRelief(world), std::nullopt) << "a part-terrain volume drives the base";

    Components::Terrain terrain = MakeGeneratedNoiseTerrain();
    terrain.BaseSource = Components::TerrainBaseSource::HeightmapAsset;
    EXPECT_FALSE(svc.BuildTiledTerrainConfig(terrain, "", GeneratedNoiseRelief{Components::TerrainNoisePreset::Rolling}).Base.Noise)
        << "a heightmap base takes the Generated noise";
}

// A Global volume with Weight 0 or NaN gives no Generated noise.
TEST(TerrainRegionBake, AGeneratedNoiseOnAVolumeOfWeightZeroIsNotTheBase)
{
    ECS::World world;
    const ECS::EntityHandle e =
        CreateGeneratedNoiseVolume(world, Components::TerrainVolumeShape::Global, Components::TerrainNoisePreset::Rolling);
    world.GetComponentForWrite<Components::TerrainModifierVolume>(e)->Weight = 0.0f;
    EXPECT_EQ(ResolveGeneratedNoiseRelief(world), std::nullopt) << "a volume of weight 0 drives the base";
    world.GetComponentForWrite<Components::TerrainModifierVolume>(e)->Weight = std::numeric_limits<float32>::quiet_NaN();
    EXPECT_EQ(ResolveGeneratedNoiseRelief(world), std::nullopt) << "a volume of weight NaN drives the base";
}

// A disabled volume, a disabled effect component and an effect with Enabled off give no Generated noise.
TEST(TerrainRegionBake, AGeneratedNoiseOnADisabledVolumeOrEffectIsNotTheBase)
{
    for (int32 off = 0; off < 3; ++off)
    {
        ECS::World world;
        const ECS::EntityHandle e = CreateGeneratedNoiseVolume(world, Components::TerrainVolumeShape::Global,
                                                               Components::TerrainNoisePreset::Rolling);
        if (off == 0)
            ECS::Entity(&world, e).SetEnabled<Components::TerrainModifierVolume>(false);
        else if (off == 1)
            ECS::Entity(&world, e).SetEnabled<Components::TerrainNoiseEffect>(false);
        else
            world.GetComponentForWrite<Components::TerrainNoiseEffect>(e)->Enabled = false;
        EXPECT_EQ(ResolveGeneratedNoiseRelief(world), std::nullopt) << "case " << off;
    }
}

// With several Global Generated noises the highest volume Priority wins; on a tie, the lowest entity index.
TEST(TerrainRegionBake, TheGeneratedNoiseOfTheHighestPriorityThenTheLowestEntityIndexWins)
{
    ECS::World world;
    const ECS::EntityHandle first =
        CreateGeneratedNoiseVolume(world, Components::TerrainVolumeShape::Global, Components::TerrainNoisePreset::Smooth);
    const ECS::EntityHandle second =
        CreateGeneratedNoiseVolume(world, Components::TerrainVolumeShape::Global, Components::TerrainNoisePreset::Rugged);
    ASSERT_LT(first.Index, second.Index);
    EXPECT_EQ(FindGeneratedNoiseVolume(world, GeneratedNoiseCandidates::SwitchedOn), first)
        << "a tie goes to the lowest entity index";
    EXPECT_EQ(ResolveGeneratedNoiseRelief(world), GeneratedNoiseRelief{Components::TerrainNoisePreset::Smooth});

    world.GetComponentForWrite<Components::TerrainModifierVolume>(second)->Priority = 1.0f;
    EXPECT_EQ(FindGeneratedNoiseVolume(world, GeneratedNoiseCandidates::SwitchedOn), second)
        << "the highest Priority does not win";
    EXPECT_EQ(ResolveGeneratedNoiseRelief(world), GeneratedNoiseRelief{Components::TerrainNoisePreset::Rugged});
}

// A Generated noise stays out of the modifier stack: a paged terrain under it holds no overlay and keeps
// streaming. A part-terrain Noise effect in Displace mode still goes through the overlay.
TEST(TerrainRegionBake, AGlobalGeneratedNoiseKeepsStreamingAndADisplaceNoiseStillUsesTheOverlay)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const auto handle = CreateResidentTiledTerrain(svc, 2);
    auto* tiled = svc.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    tiled->PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;

    ECS::World world;
    RegisterModifierLifecycleEvents(world);
    CreateTiledTerrainEntity(world, handle, 2);
    CreateGeneratedNoiseVolume(world, Components::TerrainVolumeShape::Global, Components::TerrainNoisePreset::Rolling);
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(tiled->PageOverlayCurrent);
    EXPECT_EQ(tiled->PageOverlay, nullptr) << "the Generated noise entered the modifier stack";
    EXPECT_EQ(tiled->PageOverlayRefusedBytes, 0u) << "the Generated noise turned streaming off";

    CreateNoiseModifier(world, kTiledTileWorld, 300.0f);
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(tiled->PageOverlayCurrent);
    EXPECT_NE(tiled->PageOverlay, nullptr) << "a Displace noise on a part of the terrain holds no overlay";
}
