#include <optional>
#include <gtest/gtest.h>

#include "TerrainZoneTexelTestAccess.h"
#include "AssetCore/GUID.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/Interpolation.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceRuleEval.h"
#include "TerrainECS/TerrainZoneAuthoring.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "DeathTestChild.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "TerrainRowBands.h" // TerrainECS/Source: SplatBandRows

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <string>
#include <thread>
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
constexpr float32 kSpacing = kWorldSize / static_cast<float32>(kHeightmapDim - 1); // 2.0
constexpr float32 kOrigin = -kWorldSize * 0.5f;                                    // -128

Terrain::TerrainConfig MakeTestConfig()
{
    Terrain::TerrainConfig cfg{};
    cfg.HeightmapWidth = kHeightmapDim;
    cfg.HeightmapHeight = kHeightmapDim;
    cfg.WorldSizeX = kWorldSize;
    cfg.WorldSizeZ = kWorldSize;
    cfg.HeightScale = kHeightScale;
    cfg.LODLevels = 4;
    return cfg;
}

// Flat-base terrain so a sculpt zone's Add offset lands directly in the sample.
TerrainHandle CreateFlatTerrain(TerrainService& svc)
{
    const TerrainHandle handle = svc.CreateTerrain(MakeTestConfig());
    auto* data = svc.GetTerrainData(handle);
    FillHeightfieldBaseRegion(data->Heightfield, Components::TerrainBaseSource::Flat, nullptr,
                              0, 0, static_cast<int32>(kHeightmapDim) - 1,
                              static_cast<int32>(kHeightmapDim) - 1);
    data->MarkFullDirty();
    svc.RebuildQuadtree(handle);
    data->ResetSplatmapAndCommitRange();
    return handle;
}

void EnableZoneLifecycle(ECS::World& world)
{
    world.EnableLifecycleEvents<Components::TerrainSculptZone>();
    world.EnableLifecycleEvents<Components::TerrainPaintZone>();
    world.EnableLifecycleEvents<Components::TerrainColorZone>();
}

ECS::EntityHandle CreateFlatTerrainEntity(ECS::World& world, TerrainHandle handle,
                                          Components::TerrainBaseSource baseSource)
{
    auto e = world.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = kWorldSize;
    terrain.SizeZ = kWorldSize;
    terrain.HeightScale = kHeightScale;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;
    terrain.BaseSource = baseSource;
    world.AddComponentImmediate<Components::Terrain>(e, terrain);
    world.AddComponentImmediate<Components::WorldTransform>(e, Components::WorldTransform{});
    return e;
}

// Column-major Y-rotation * per-axis scale, translation in XZ. Built so the
// modifier gather extracts yaw = yawRad (atan2(m[8],m[10])) and XZ scale =
// (scaleX, scaleZ) (column basis lengths).
Components::WorldTransform MakeYRotScaleXf(float32 x, float32 z, float32 yawRad,
                                           float32 scaleX, float32 scaleZ)
{
    Components::WorldTransform xf{};
    const float32 c = std::cos(yawRad);
    const float32 s = std::sin(yawRad);
    xf.Basis[0] = glm::vec3(c * scaleX, 0.0f, -s * scaleX);
    xf.Basis[1] = glm::vec3(0.0f, 1.0f, 0.0f);
    xf.Basis[2] = glm::vec3(s * scaleZ, 0.0f, c * scaleZ);
    xf.Position = Mathematics::WorldPosition{x, 0.0, z};
    return xf;
}

// Payload whose R32F offset ramps linearly with U: offset = scale * (x/(dim-1)).
// Bilinear sampling of a linear field is exact, so the baked offset is a closed
// form of the zone-local U at each terrain sample.
TerrainZonePayload MakeRampPayload(uint32 dim, float32 scale)
{
    TerrainZonePayload p;
    p.Allocate(ZonePayloadFormat::SculptOffsetR32F, dim, dim);
    for (uint32 zz = 0; zz < dim; ++zz)
        for (uint32 xx = 0; xx < dim; ++xx)
            TestZoneTexels::Offset(p, static_cast<size_t>(zz) * dim + xx) =
                scale * (static_cast<float32>(xx) / static_cast<float32>(dim - 1));
    return p;
}

ECS::EntityHandle CreateSculptZone(ECS::World& world, const GUID& payload,
                                   float32 extentX, float32 extentZ,
                                   const Components::WorldTransform& xf,
                                   Components::TerrainModifierBlend blend =
                                       Components::TerrainModifierBlend::Add)
{
    auto e = world.CreateEntity();
    Components::TerrainSculptZone z{};
    z.ExtentX = extentX;
    z.ExtentZ = extentZ;
    z.Falloff = 0.0f;
    z.Priority = 1000.0f;
    z.Blend = blend;
    z.PayloadRef.Set(payload);
    world.AddComponentImmediate<Components::TerrainSculptZone>(e, z);
    world.AddComponentImmediate<Components::WorldTransform>(e, xf);
    return e;
}

int32 SampleForWorldX(float32 worldX) { return static_cast<int32>(std::lround((worldX - kOrigin) / kSpacing)); }

float32 SampleAtWorld(const Terrain::HeightfieldData& hf, float32 worldX, float32 worldZ)
{
    return hf.GetSample(static_cast<uint32>(SampleForWorldX(worldX)),
                        static_cast<uint32>(SampleForWorldX(worldZ)));
}
} // namespace

// ---------------------------------------------------------------------------
// Bake-quiescence guard (distinct from the command's structural correctness,
// which TerrainZoneStrokeCommandTests covers): a whole-payload restore via
// SetZonePayload — the store-side effect of a stroke undo — must re-bake ONCE
// and then settle. A non-settling gate here would busy-loop the editor tick.
// ---------------------------------------------------------------------------
TEST(TerrainZoneBake, StrokeUndoQuiescesAfterRebake)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TerrainHandle handle = CreateFlatTerrain(svc);
    auto* data = svc.GetTerrainData(handle);

    const GUID payload = GUID::Generate();
    svc.SeedZonePayloadForTests(payload, MakeRampPayload(33, 32.0f)); // small dims
    svc.NotifyZonePayloadEdited(payload, 0, 0, 33, 33);

    ECS::World world;
    EnableZoneLifecycle(world);
    CreateFlatTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);
    auto zone = CreateSculptZone(world, payload, 16.0f, 16.0f,
                                 MakeYRotScaleXf(0.0f, 0.0f, 0.0f, 1.0f, 1.0f));

    TerrainModifierSystem system;
    // Settle the initial stroke: bake, then confirm idle frames do not re-bake.
    system.Update(world, 1.0f / 60.0f);
    const uint64 vSettled = data->HeightfieldVersion;
    for (int i = 0; i < 5; ++i)
        system.Update(world, 1.0f / 60.0f);
    ASSERT_EQ(data->HeightfieldVersion, vSettled) << "stroke did not settle before undo";

    // Simulate an auto-grown stroke: larger payload dims + a wider component
    // extent, then a dab.
    svc.SetZonePayload(payload, MakeRampPayload(65, 40.0f)); // grown dims
    {
        auto* z = world.GetComponentForWrite<Components::TerrainSculptZone>(zone);
        z->ExtentX = 32.0f;
        z->ExtentZ = 32.0f;
    }
    world.SwapLifecycleEvents();
    svc.NotifyZonePayloadEdited(payload, 10, 10, 20, 20);
    system.Update(world, 1.0f / 60.0f);

    // Undo the stroke exactly as ZonePayloadStrokeCommand does: restore the
    // pre-stroke payload (smaller dims) WITHOUT reverting the grown component
    // extent (a non-compound stroke leaves the component change in place).
    svc.SetZonePayload(payload, MakeRampPayload(33, 32.0f));

    // The undo must bake at most a bounded number of times, then quiesce. A
    // non-settling gate would keep incrementing HeightfieldVersion forever.
    uint64 prev = data->HeightfieldVersion;
    int bakesAfterUndo = 0;
    for (int i = 0; i < 50; ++i)
    {
        system.Update(world, 1.0f / 60.0f);
        if (data->HeightfieldVersion != prev)
        {
            ++bakesAfterUndo;
            prev = data->HeightfieldVersion;
        }
    }
    // One re-bake for the restore is expected; anything beyond a tiny bound is
    // the runaway loop.
    EXPECT_LE(bakesAfterUndo, 2) << "undo did not quiesce — bake kept re-triggering";

    // And it is genuinely idle now.
    const uint64 vNow = data->HeightfieldVersion;
    for (int i = 0; i < 5; ++i)
        system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(data->HeightfieldVersion, vNow);
}

// Bake-quiescence guard: removing a zone entity + evicting its payload — the
// store/world effect of an auto-created stroke's undo — must let the modifier
// bake settle, not keep re-triggering the gate every frame.
TEST(TerrainZoneBake, CompoundUndoRemovesZoneAndQuiesces)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TerrainHandle handle = CreateFlatTerrain(svc);
    auto* data = svc.GetTerrainData(handle);

    ECS::World world;
    EnableZoneLifecycle(world);
    CreateFlatTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);

    // Zone A already exists; snapshot the world without zone B.
    const GUID payloadA = GUID::Generate();
    svc.SeedZonePayloadForTests(payloadA, MakeRampPayload(33, 20.0f));
    CreateSculptZone(world, payloadA, 16.0f, 16.0f, MakeYRotScaleXf(-40.0f, 0.0f, 0.0f, 1.0f, 1.0f));
    world.SwapLifecycleEvents();

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    const std::vector<uint8> worldBeforeB = world.SerializeWorld();

    // "Auto-create stroke": zone B appears + its payload is authored.
    const GUID payloadB = GUID::Generate();
    svc.SeedZonePayloadForTests(payloadB, MakeRampPayload(33, 20.0f));
    svc.NotifyZonePayloadEdited(payloadB, 0, 0, 33, 33);
    CreateSculptZone(world, payloadB, 16.0f, 16.0f, MakeYRotScaleXf(40.0f, 0.0f, 0.0f, 1.0f, 1.0f));
    world.SwapLifecycleEvents();
    system.Update(world, 1.0f / 60.0f);

    // Compound undo: restore the world without zone B + evict its payload.
    world.DeserializeWorld(worldBeforeB);
    EnableZoneLifecycle(world); // DeserializeWorld resets the world
    world.SwapLifecycleEvents();
    svc.EvictZonePayload(payloadB);

    // Bounded: the undo must re-bake a small number of times then quiesce.
    uint64 prev = data->HeightfieldVersion;
    int bakes = 0;
    for (int i = 0; i < 50; ++i)
    {
        system.Update(world, 1.0f / 60.0f);
        world.SwapLifecycleEvents();
        if (data->HeightfieldVersion != prev)
        {
            ++bakes;
            prev = data->HeightfieldVersion;
        }
    }
    EXPECT_LE(bakes, 3) << "compound undo did not quiesce — bake kept re-triggering";
}

// ---------------------------------------------------------------------------
// Payload codec round-trip.
// ---------------------------------------------------------------------------
TEST(TerrainZonePayload, CodecRoundTripsSculptAndPaint)
{
    TerrainZonePayload sculpt = MakeRampPayload(17, 3.5f);
    TestZoneTexels::Offset(sculpt, 3) = -12.25f; // include a negative offset
    const std::vector<uint8> sBlob = EncodeZonePayload(sculpt);
    TerrainZonePayload sOut;
    ASSERT_TRUE(DecodeZonePayload(sBlob.data(), sBlob.size(), sOut));
    EXPECT_EQ(sOut.Format(), ZonePayloadFormat::SculptOffsetR32F);
    EXPECT_EQ(sOut.Width(), 17u);
    EXPECT_EQ(sOut.Height(), 17u);
    EXPECT_EQ(TestZoneTexels::Rows<float32>(sOut), TestZoneTexels::Rows<float32>(sculpt));

    TerrainZonePayload paint;
    paint.Allocate(ZonePayloadFormat::PaintMaskR8, 9, 5);
    for (size_t i = 0; i < paint.TexelCount(); ++i)
        TestZoneTexels::Mask(paint, i) = static_cast<uint8>(i * 7u);
    const std::vector<uint8> pBlob = EncodeZonePayload(paint);
    TerrainZonePayload pOut;
    ASSERT_TRUE(DecodeZonePayload(pBlob.data(), pBlob.size(), pOut));
    EXPECT_EQ(pOut.Format(), ZonePayloadFormat::PaintMaskR8);
    EXPECT_EQ(pOut.Width(), 9u);
    EXPECT_EQ(pOut.Height(), 5u);
    EXPECT_EQ(TestZoneTexels::Rows<uint8>(pOut), TestZoneTexels::Rows<uint8>(paint));
}

// A colour payload carries four floats per texel (straight colour and weight) through the
// .tzone codec exactly, including a weight of 0 (identity) and the small steps a soft dab writes.
TEST(TerrainZonePayload, CodecRoundTripsColor)
{
    TerrainZonePayload color;
    color.Allocate(ZonePayloadFormat::ColorRGBA32F, 7, 3);
    ASSERT_EQ((color.TexelCount() * kZonePayloadColorChannels), 7u * 3u * kZonePayloadColorChannels);
    for (size_t i = 0; i < (color.TexelCount() * kZonePayloadColorChannels); ++i)
        TestZoneTexels::Color(color, i) = static_cast<float32>(i) * 0.0013f;
    const std::vector<uint8> blob = EncodeZonePayload(color);
    TerrainZonePayload out;
    ASSERT_TRUE(DecodeZonePayload(blob.data(), blob.size(), out));
    EXPECT_EQ(out.Format(), ZonePayloadFormat::ColorRGBA32F);
    EXPECT_EQ(out.Width(), 7u);
    EXPECT_EQ(out.Height(), 3u);
    EXPECT_EQ(TestZoneTexels::Rows<float32>(out), TestZoneTexels::Rows<float32>(color));
    EXPECT_EQ(out.Format(), ZonePayloadFormat::ColorRGBA32F);
}

TEST(TerrainZonePayload, DecodeRejectsGarbage)
{
    const uint8 garbage[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    TerrainZonePayload out;
    EXPECT_FALSE(DecodeZonePayload(garbage, sizeof(garbage), out));
    EXPECT_FALSE(DecodeZonePayload(nullptr, 0, out));

    // Correct header but truncated data must be rejected.
    TerrainZonePayload full = MakeRampPayload(8, 1.0f);
    std::vector<uint8> blob = EncodeZonePayload(full);
    blob.resize(blob.size() - 4);
    EXPECT_FALSE(DecodeZonePayload(blob.data(), blob.size(), out));
}

// A colour payload holding NaN or infinity in a colour channel or the weight is refused whole.
TEST(TerrainZonePayload, DecodeRejectsNonFiniteColor)
{
    for (const float32 bad : {std::numeric_limits<float32>::quiet_NaN(), std::numeric_limits<float32>::infinity()})
    {
        for (uint32 channel : {0u, 3u})
        {
            TerrainZonePayload color;
            color.Allocate(ZonePayloadFormat::ColorRGBA32F, 2, 2);
            TestZoneTexels::Color(color, kZonePayloadColorChannels + channel) = bad;
            const std::vector<uint8> blob = EncodeZonePayload(color);
            TerrainZonePayload out;
            EXPECT_FALSE(DecodeZonePayload(blob.data(), blob.size(), out)) << "channel " << channel;
            EXPECT_FALSE(out.TexelView().IsLoaded());
        }
    }
}

// ---------------------------------------------------------------------------
// Zone-local UV sampling: identity, rotation, scale — hand-computed oracles.
// ---------------------------------------------------------------------------
TEST(TerrainZoneBake, SamplesPayloadInZoneLocalUV_Identity)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TerrainHandle handle = CreateFlatTerrain(svc);
    auto* data = svc.GetTerrainData(handle);

    constexpr float32 kExtent = 32.0f;
    constexpr float32 kRampScale = 64.0f; // offset(u) = 64*u world units
    const GUID payload = GUID::Generate();
    svc.SeedZonePayloadForTests(payload, MakeRampPayload(33, kRampScale));

    ECS::World world;
    EnableZoneLifecycle(world);
    CreateFlatTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);
    CreateSculptZone(world, payload, kExtent, kExtent,
                     MakeYRotScaleXf(0.0f, 0.0f, 0.0f, 1.0f, 1.0f));

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    // Center: u=0.5 -> offset 32 -> 32/64 = 0.5.
    EXPECT_NEAR(SampleAtWorld(data->Heightfield, 0.0f, 0.0f), 0.5f, 1e-3f);
    // +16 in local X: u=0.75 -> offset 48 -> 0.75.
    EXPECT_NEAR(SampleAtWorld(data->Heightfield, 16.0f, 0.0f), 0.75f, 1e-3f);
    // -16 in local X: u=0.25 -> offset 16 -> 0.25.
    EXPECT_NEAR(SampleAtWorld(data->Heightfield, -16.0f, 0.0f), 0.25f, 1e-3f);
    // Outside the rect: no effect (base is flat 0).
    EXPECT_NEAR(SampleAtWorld(data->Heightfield, 60.0f, 0.0f), 0.0f, 1e-3f);
}

TEST(TerrainZoneBake, SamplesPayloadInZoneLocalUV_Rotated90)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TerrainHandle handle = CreateFlatTerrain(svc);
    auto* data = svc.GetTerrainData(handle);

    constexpr float32 kExtent = 32.0f;
    constexpr float32 kRampScale = 64.0f;
    const GUID payload = GUID::Generate();
    svc.SeedZonePayloadForTests(payload, MakeRampPayload(33, kRampScale));

    ECS::World world;
    EnableZoneLifecycle(world);
    CreateFlatTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);
    // Yaw = +90 deg turns +Z toward +X, so the zone's local +X (increasing U) is world -Z.
    CreateSculptZone(world, payload, kExtent, kExtent,
                     MakeYRotScaleXf(0.0f, 0.0f, 1.57079632679f, 1.0f, 1.0f));

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    // Local +X runs along world -Z: world (0,-16) -> u=0.75 -> 0.75.
    EXPECT_NEAR(SampleAtWorld(data->Heightfield, 0.0f, -16.0f), 0.75f, 1e-3f);
    EXPECT_NEAR(SampleAtWorld(data->Heightfield, 0.0f, 16.0f), 0.25f, 1e-3f);
    // World +X now runs along local ±Z (constant U=0.5) -> center offset 0.5.
    EXPECT_NEAR(SampleAtWorld(data->Heightfield, 16.0f, 0.0f), 0.5f, 1e-3f);
}

TEST(TerrainZoneBake, SamplesPayloadInZoneLocalUV_Scaled2x)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TerrainHandle handle = CreateFlatTerrain(svc);
    auto* data = svc.GetTerrainData(handle);

    constexpr float32 kExtent = 32.0f;
    constexpr float32 kRampScale = 64.0f;
    const GUID payload = GUID::Generate();
    svc.SeedZonePayloadForTests(payload, MakeRampPayload(33, kRampScale));

    ECS::World world;
    EnableZoneLifecycle(world);
    CreateFlatTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);
    // XZ scale 2x: the effective world half-extent is 64, so world +32 sits at
    // u=0.75 (it would have been the rect edge at scale 1).
    CreateSculptZone(world, payload, kExtent, kExtent,
                     MakeYRotScaleXf(0.0f, 0.0f, 0.0f, 2.0f, 2.0f));

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    EXPECT_NEAR(SampleAtWorld(data->Heightfield, 32.0f, 0.0f), 0.75f, 1e-3f);
    EXPECT_NEAR(SampleAtWorld(data->Heightfield, -32.0f, 0.0f), 0.25f, 1e-3f);
    // Beyond the scaled rect (world +80 > 64) there is no effect.
    EXPECT_NEAR(SampleAtWorld(data->Heightfield, 80.0f, 0.0f), 0.0f, 1e-3f);
}

// ---------------------------------------------------------------------------
// Payload-dirty-rect: a brush stroke re-bakes only the dab's footprint, and the
// region re-bake is bit-identical to a full bake of the final payload (§3.2).
// ---------------------------------------------------------------------------
TEST(TerrainZoneBake, PayloadStrokeDirtiesSubRectNotWholeZone)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();

    // Terrain A: initial bake, then a small payload edit -> region re-bake.
    const TerrainHandle handleA = CreateFlatTerrain(svc);
    auto* dataA = svc.GetTerrainData(handleA);

    constexpr float32 kExtent = 60.0f; // large zone: full-zone re-bake would be big
    const GUID payload = GUID::Generate();
    svc.SeedZonePayloadForTests(payload, MakeRampPayload(121, 32.0f));

    ECS::World worldA;
    EnableZoneLifecycle(worldA);
    CreateFlatTerrainEntity(worldA, handleA, Components::TerrainBaseSource::Flat);
    CreateSculptZone(worldA, payload, kExtent, kExtent,
                     MakeYRotScaleXf(0.0f, 0.0f, 0.0f, 1.0f, 1.0f));

    TerrainModifierSystem systemA;
    systemA.Update(worldA, 1.0f / 60.0f); // full initial bake
    const uint64 cursor = dataA->HeightfieldVersion;

    // Stroke: bump a small interior texel block near the payload center.
    std::optional<ZoneTexelWriter> writer = svc.EditZoneTexels(payload);
    ASSERT_TRUE(writer.has_value());
    const int32 dabMin = 58, dabMax = 63; // texels (of 121) — a tiny footprint
    for (int32 tz = dabMin; tz < dabMax; ++tz)
        for (int32 tx = dabMin; tx < dabMax; ++tx)
            writer->Offset(static_cast<uint32>(tx), static_cast<uint32>(tz)) += 20.0f;
    svc.NotifyZonePayloadEdited(payload, dabMin, dabMin, dabMax, dabMax);

    systemA.Update(worldA, 1.0f / 60.0f); // region re-bake of the dab

    DirtyRegionLog::Region region;
    ASSERT_TRUE(dataA->HeightfieldDirtyLog.CollectSince(cursor, region));
    // The dirty rect must be a small sub-rect, NOT the whole zone footprint
    // (~60 texels wide at 2 samples/m). The dab spans ~2.5 m, so << 20 samples.
    EXPECT_LT(region.MaxX - region.MinX, 20);
    EXPECT_LT(region.MaxZ - region.MinZ, 20);
    EXPECT_GT(region.MaxX, region.MinX);

    // Terrain B: fresh full bake of the FINAL payload state.
    const TerrainHandle handleB = CreateFlatTerrain(svc);
    auto* dataB = svc.GetTerrainData(handleB);
    ECS::World worldB;
    EnableZoneLifecycle(worldB);
    CreateFlatTerrainEntity(worldB, handleB, Components::TerrainBaseSource::Flat);
    CreateSculptZone(worldB, payload, kExtent, kExtent,
                     MakeYRotScaleXf(0.0f, 0.0f, 0.0f, 1.0f, 1.0f));
    TerrainModifierSystem systemB;
    systemB.Update(worldB, 1.0f / 60.0f);

    // Region re-bake must be bit-identical to the full bake everywhere.
    ASSERT_EQ(dataA->Heightfield.GetSampleCount(), dataB->Heightfield.GetSampleCount());
    EXPECT_EQ(0, std::memcmp(dataA->Heightfield.GetRawSamples(),
                             dataB->Heightfield.GetRawSamples(),
                             dataA->Heightfield.GetSampleCount() * sizeof(float32)));
}

// A moved zone dirties old ∪ new bounds (geometry change path), unchanged from
// the existing modifier machinery — proves zones relocate non-destructively.
TEST(TerrainZoneBake, MovingZoneDirtiesOldAndNewBounds)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TerrainHandle handle = CreateFlatTerrain(svc);
    auto* data = svc.GetTerrainData(handle);

    const GUID payload = GUID::Generate();
    svc.SeedZonePayloadForTests(payload, MakeRampPayload(33, 32.0f));

    ECS::World world;
    EnableZoneLifecycle(world);
    CreateFlatTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);
    auto zone = CreateSculptZone(world, payload, 16.0f, 16.0f,
                                 MakeYRotScaleXf(-40.0f, 0.0f, 0.0f, 1.0f, 1.0f));

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    const uint64 cursor = data->HeightfieldVersion;

    // Move the zone from x=-40 to x=+40.
    auto* xf = world.GetComponentForWrite<Components::WorldTransform>(zone);
    ASSERT_NE(xf, nullptr);
    *xf = MakeYRotScaleXf(40.0f, 0.0f, 0.0f, 1.0f, 1.0f);
    system.Update(world, 1.0f / 60.0f);

    DirtyRegionLog::Region region;
    ASSERT_TRUE(data->HeightfieldDirtyLog.CollectSince(cursor, region));
    // Must span from the old footprint (world -56) to the new (world +56).
    EXPECT_LT(SampleForWorldX(-56.0f) + 2, region.MinX + 4); // rough left cover
    EXPECT_LE(region.MinX, SampleForWorldX(-40.0f));
    EXPECT_GE(region.MaxX, SampleForWorldX(40.0f));
}

// ---------------------------------------------------------------------------
// Paint zone: a mask paints its target layer weight into the splatmap.
// ---------------------------------------------------------------------------
TEST(TerrainZoneBake, PaintZoneWritesLayerWeight)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TerrainHandle handle = CreateFlatTerrain(svc);
    auto* data = svc.GetTerrainData(handle);

    // Full-strength mask over the whole payload.
    TerrainZonePayload mask;
    mask.Allocate(ZonePayloadFormat::PaintMaskR8, 33, 33);
    TestZoneTexels::Fill<uint8>(mask, static_cast<uint8>(255));
    const GUID payload = GUID::Generate();
    svc.SeedZonePayloadForTests(payload, std::move(mask));

    ECS::World world;
    EnableZoneLifecycle(world);
    CreateFlatTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);

    auto e = world.CreateEntity();
    Components::TerrainPaintZone z{};
    z.ExtentX = 24.0f;
    z.ExtentZ = 24.0f;
    z.Falloff = 0.0f;
    z.Priority = 1000.0f;
    z.LayerIndex = 2; // dirt
    z.Strength = 1.0f;
    z.PayloadRef.Set(payload);
    world.AddComponentImmediate<Components::TerrainPaintZone>(e, z);
    world.AddComponentImmediate<Components::WorldTransform>(
        e, MakeYRotScaleXf(0.0f, 0.0f, 0.0f, 1.0f, 1.0f));

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    // Center splat texel: layer 2 (dirt) gains real weight from the mask paint.
    // Full-weight paint over full-grass renormalizes to a 50/50 split (PaintLayer
    // math, mask-scaled) — the signal is that layer 2 rose from ~0 to a large
    // share inside the zone, vs staying near 0 outside it.
    const uint32 cx = static_cast<uint32>(SampleForWorldX(0.0f));
    const size_t base = (static_cast<size_t>(cx) * data->SplatmapWidth + cx) * 4;
    ASSERT_LT(base + 3, data->Splatmap.size());
    EXPECT_GT(data->Splatmap[base + 2], 100);
    // A texel outside the zone keeps its procedural weights (layer 2 near 0).
    const uint32 ox = static_cast<uint32>(SampleForWorldX(100.0f));
    const size_t obase = (static_cast<size_t>(cx) * data->SplatmapWidth + ox) * 4;
    EXPECT_LT(data->Splatmap[obase + 2], 100);
    EXPECT_GT(data->Splatmap[base + 2], data->Splatmap[obase + 2]);
}

// A paint zone turned +90 degrees about +Y: +Z turns toward +X, so the mask's painted half
// (local -X) lies at world +Z and its empty half at world -Z.
TEST(TerrainZoneBake, TurnedPaintZoneTurnsWithItsEntity)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TerrainHandle handle = CreateFlatTerrain(svc);
    auto* data = svc.GetTerrainData(handle);

    constexpr uint32 kMaskDim = 33;
    TerrainZonePayload mask;
    mask.Allocate(ZonePayloadFormat::PaintMaskR8, kMaskDim, kMaskDim);
    for (uint32 z = 0; z < kMaskDim; ++z)
        for (uint32 x = 0; x < kMaskDim / 2; ++x)
            TestZoneTexels::Mask(mask, static_cast<size_t>(z) * kMaskDim + x) = 255;
    const GUID payload = GUID::Generate();
    svc.SeedZonePayloadForTests(payload, std::move(mask));

    ECS::World world;
    EnableZoneLifecycle(world);
    CreateFlatTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);

    auto e = world.CreateEntity();
    Components::TerrainPaintZone z{};
    z.ExtentX = 24.0f;
    z.ExtentZ = 24.0f;
    z.Falloff = 0.0f;
    z.Priority = 1000.0f;
    z.LayerIndex = 2; // dirt
    z.Strength = 1.0f;
    z.PayloadRef.Set(payload);
    world.AddComponentImmediate<Components::TerrainPaintZone>(e, z);
    world.AddComponentImmediate<Components::WorldTransform>(
        e, MakeYRotScaleXf(0.0f, 0.0f, 1.57079632679f, 1.0f, 1.0f));

    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);

    const uint32 cx = static_cast<uint32>(SampleForWorldX(0.0f));
    const auto dirtAtZ = [data, cx](float32 worldZ)
    {
        const uint32 sz = static_cast<uint32>(SampleForWorldX(worldZ));
        return data->Splatmap[(static_cast<size_t>(sz) * data->SplatmapWidth + cx) * 4 + 2];
    };
    EXPECT_GT(dirtAtZ(12.0f), 100) << "the painted half is not at world +Z: the zone turns against its entity";
    EXPECT_LT(dirtAtZ(-12.0f), 100) << "the empty half is painted at world -Z: the zone turns against its entity";
}

// A paint zone reads an R8 mask and nothing else: pointed at a colour payload (four floats per
// texel), it paints nothing, so the splat equals the splat of the same terrain with no zone.
TEST(TerrainZoneBake, ColorPayloadNeverReachesAPaintZone)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TerrainHandle handle = CreateFlatTerrain(svc);
    auto* data = svc.GetTerrainData(handle);

    TerrainZonePayload color;
    color.Allocate(ZonePayloadFormat::ColorRGBA32F, 33, 33);
    TestZoneTexels::Fill<float32>(color, 1.0f);
    const GUID payload = GUID::Generate();
    svc.SeedZonePayloadForTests(payload, std::move(color));

    ECS::World world;
    EnableZoneLifecycle(world);
    CreateFlatTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);
    // A sculpt zone with no payload keeps the bake running, so the splat is baked with and
    // without the paint zone by the same path.
    CreateSculptZone(world, GUID{}, 8.0f, 8.0f, MakeYRotScaleXf(90.0f, 90.0f, 0.0f, 1.0f, 1.0f));
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    const std::vector<uint8> withoutZone = data->Splatmap;
    ASSERT_FALSE(withoutZone.empty());

    auto e = world.CreateEntity();
    Components::TerrainPaintZone z{};
    z.ExtentX = 24.0f;
    z.ExtentZ = 24.0f;
    z.Falloff = 0.0f;
    z.LayerIndex = 2;
    z.PayloadRef.Set(payload);
    world.AddComponentImmediate<Components::TerrainPaintZone>(e, z);
    world.AddComponentImmediate<Components::WorldTransform>(e, MakeYRotScaleXf(0.0f, 0.0f, 0.0f, 1.0f, 1.0f));
    system.Update(world, 1.0f / 60.0f);

    EXPECT_EQ(data->Splatmap, withoutZone);
}

namespace
{
void TickZoneScene(ECS::World& world, TerrainModifierSystem& system, int32 ticks)
{
    for (int32 i = 0; i < ticks; ++i)
    {
        system.Update(world, 1.0f / 60.0f);
        world.SwapLifecycleEvents();
    }
}

// Bakes a ramp sculpt zone on flat terrain and returns the heights. The payload source stands in for
// the asset registry: with registersLate, the payload registers only after the zone's first gathers.
std::vector<float32> BakeRampZoneHeights(bool registersLate)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const TerrainHandle handle = CreateFlatTerrain(svc);
    const auto* data = svc.GetTerrainData(handle);

    const GUID payload = GUID::Generate();
    bool registered = !registersLate;
    svc.SetZonePayloadSourceForTests([&registered, payload](const GUID& guid, TerrainZonePayload& out) {
        if (!registered || guid != payload)
            return false;
        out = MakeRampPayload(33, 32.0f);
        return true;
    });

    ECS::World world;
    EnableZoneLifecycle(world);
    CreateFlatTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);
    CreateSculptZone(world, payload, 16.0f, 16.0f, MakeYRotScaleXf(0.0f, 0.0f, 0.0f, 1.0f, 1.0f));

    TerrainModifierSystem system;
    TickZoneScene(world, system, 4);
    if (registersLate)
    {
        EXPECT_EQ(SampleAtWorld(data->Heightfield, 0.0f, 0.0f), 0.0f) << "the zone baked before its payload registered";
        registered = true;
        svc.EnqueueAssetInvalidation(payload);
        TickZoneScene(world, system, 4);
    }
    const float32* samples = data->Heightfield.GetRawSamples();
    return std::vector<float32>(samples, samples + data->Heightfield.GetSampleCount());
}
} // namespace

// A .tzone made or repaired while its scene is open: the zone's gather finds no payload, then the
// payload registers. Its asset event must reach the bake, as if the payload was there from the start.
TEST(TerrainZoneBake, PayloadRegisteredAfterItsZoneReachesTheBake)
{
    const std::vector<float32> fromStart = BakeRampZoneHeights(false);
    const std::vector<float32> late = BakeRampZoneHeights(true);
    ASSERT_EQ(late.size(), fromStart.size());
    EXPECT_TRUE(std::any_of(fromStart.begin(), fromStart.end(), [](float32 h) { return h != 0.0f; }))
        << "the ramp zone baked nothing, so the comparison below proves nothing";
    EXPECT_EQ(std::memcmp(late.data(), fromStart.data(), late.size() * sizeof(float32)), 0)
        << "a payload registered after its zone's gather never reached the bake";
}

// ---------------------------------------------------------------------------
// Auto-grow authoring math (design §3.2 auto-create / auto-grow up to a cap).
// ---------------------------------------------------------------------------
TEST(TerrainZoneAuthoring, FitClampsToCap)
{
    ZoneAuthoringSettings s;
    s.MaxExtent = 64.0f;
    s.Padding = 4.0f;
    ZoneFootprint fit = FitZoneToDab(10.0f, 20.0f, 8.0f, s);
    EXPECT_FLOAT_EQ(fit.CenterX, 10.0f);
    EXPECT_FLOAT_EQ(fit.CenterZ, 20.0f);
    EXPECT_FLOAT_EQ(fit.ExtentX, 12.0f); // 8 + 4 padding
    // A huge brush clamps to the cap.
    ZoneFootprint big = FitZoneToDab(0.0f, 0.0f, 500.0f, s);
    EXPECT_FLOAT_EQ(big.ExtentX, 64.0f);
    EXPECT_FLOAT_EQ(big.ExtentZ, 64.0f);
}

TEST(TerrainZoneAuthoring, GrowExpandsUntilCapThenFails)
{
    ZoneAuthoringSettings s;
    s.MaxExtent = 40.0f;
    s.Padding = 2.0f;
    ZoneFootprint fp = FitZoneToDab(0.0f, 0.0f, 8.0f, s); // extent 10, center 0

    // A dab within reach grows the footprint and re-centers.
    ASSERT_TRUE(GrowZoneToDab(fp, 20.0f, 0.0f, 8.0f, s));
    EXPECT_GT(fp.ExtentX, 10.0f);
    EXPECT_LE(fp.ExtentX, 40.0f);

    // A dab far outside the cap fails and leaves the footprint untouched.
    const ZoneFootprint before = fp;
    EXPECT_FALSE(GrowZoneToDab(fp, 1000.0f, 0.0f, 8.0f, s));
    EXPECT_FLOAT_EQ(fp.ExtentX, before.ExtentX);
    EXPECT_FLOAT_EQ(fp.CenterX, before.CenterX);
}

TEST(TerrainZoneAuthoring, RegrowPreservesExistingTexels)
{
    ZoneAuthoringSettings s;
    s.TexelsPerMeter = 1.0f;
    ZoneFootprint oldFp{0.0f, 0.0f, 8.0f, 8.0f};
    const uint32 oldDim = PayloadDimForExtent(8.0f, s); // 2*8*1 + 1 = 17

    TerrainZonePayload old;
    old.Allocate(ZonePayloadFormat::SculptOffsetR32F, oldDim, oldDim);
    // Distinctive center value.
    const uint32 cc = oldDim / 2;
    TestZoneTexels::Offset(old, static_cast<size_t>(cc) * oldDim + cc) = 7.0f;

    // Grow the footprint symmetrically; density is constant, so the old center
    // texel must survive at the new center.
    ZoneFootprint newFp{0.0f, 0.0f, 16.0f, 16.0f};
    const uint32 newDim = PayloadDimForExtent(16.0f, s); // 33
    TerrainZonePayload grown = RegrowPayload(old, oldFp, newFp, newDim, newDim);
    ASSERT_EQ(grown.Width(), newDim);
    const uint32 nc = newDim / 2;
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(grown, static_cast<size_t>(nc) * newDim + nc), 7.0f);
    // A corner far from the old data stays zero.
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(grown, 0), 0.0f);
}

// A regrown colour payload keeps every channel of the old block and is identity (weight 0,
// colour 0) on every texel the old block did not cover.
TEST(TerrainZoneAuthoring, RegrowColorIsIdentityOutsideTheOldBlock)
{
    ZoneAuthoringSettings s;
    s.TexelsPerMeter = 1.0f;
    const ZoneFootprint oldFp{0.0f, 0.0f, 8.0f, 8.0f};
    const uint32 oldDim = PayloadDimForExtent(8.0f, s); // 17
    TerrainZonePayload old;
    old.Allocate(ZonePayloadFormat::ColorRGBA32F, oldDim, oldDim);
    for (size_t i = 0; i < (old.TexelCount() * kZonePayloadColorChannels); i += kZonePayloadColorChannels)
    {
        TestZoneTexels::Color(old, i + 0) = 0.25f;
        TestZoneTexels::Color(old, i + 1) = 0.5f;
        TestZoneTexels::Color(old, i + 2) = 0.75f;
        TestZoneTexels::Color(old, i + 3) = 0.6f;
    }

    const ZoneFootprint newFp{0.0f, 0.0f, 16.0f, 16.0f};
    const uint32 newDim = PayloadDimForExtent(16.0f, s); // 33
    const TerrainZonePayload grown = RegrowPayload(old, oldFp, newFp, newDim, newDim);
    ASSERT_EQ(grown.Format(), ZonePayloadFormat::ColorRGBA32F);
    ASSERT_EQ((grown.TexelCount() * kZonePayloadColorChannels), static_cast<size_t>(newDim) * newDim * kZonePayloadColorChannels);
    const uint32 lo = (newDim - oldDim) / 2;
    const uint32 hi = lo + oldDim - 1;
    for (uint32 z = 0; z < newDim; ++z)
        for (uint32 x = 0; x < newDim; ++x)
        {
            const float32* t =
                reinterpret_cast<const float32*>(TestZoneTexels::TexelBytes(grown, static_cast<size_t>(z) * newDim + x));
            const bool inside = x >= lo && x <= hi && z >= lo && z <= hi;
            if (inside)
            {
                EXPECT_FLOAT_EQ(t[0], 0.25f);
                EXPECT_FLOAT_EQ(t[3], 0.6f);
            }
            else
            {
                EXPECT_EQ(t[0], 0.0f) << x << "," << z;
                EXPECT_EQ(t[1], 0.0f) << x << "," << z;
                EXPECT_EQ(t[2], 0.0f) << x << "," << z;
                EXPECT_EQ(t[3], 0.0f) << x << "," << z;
            }
        }
}

namespace
{
// Lowers the payload with the brush's smoothstep dab (TerrainBrushTool::ApplyDab).
void LowerZoneDab(TerrainZonePayload& payload, const ZoneFootprint& fp, float32 hitX, float32 hitZ,
                  float32 radius, float32 strength)
{
    for (uint32 tz = 0; tz < payload.Height(); ++tz)
        for (uint32 tx = 0; tx < payload.Width(); ++tx)
        {
            const float32 worldX = fp.CenterX - fp.ExtentX
                + static_cast<float32>(tx) * 2.0f * fp.ExtentX / static_cast<float32>(payload.Width() - 1);
            const float32 worldZ = fp.CenterZ - fp.ExtentZ
                + static_cast<float32>(tz) * 2.0f * fp.ExtentZ / static_cast<float32>(payload.Height() - 1);
            const float32 distance = std::hypot(worldX - hitX, worldZ - hitZ);
            if (distance > radius)
                continue;
            const float32 t = 1.0f - distance / radius;
            TestZoneTexels::Offset(payload, static_cast<size_t>(tz) * payload.Width() + tx) -= strength * Math::SmoothStep(0.0f, 1.0f, t);
        }
}

// The largest height change between neighbor texels along the payload row nearest `worldZ`.
float32 LargestRowStep(const TerrainZonePayload& payload, const ZoneFootprint& fp, float32 worldZ)
{
    float32 tx = 0.0f;
    float32 tz = 0.0f;
    WorldToPayloadTexel(fp, payload.Width(), payload.Height(), fp.CenterX, worldZ, tx, tz);
    const size_t row = static_cast<size_t>(std::lround(tz)) * payload.Width();
    float32 largest = 0.0f;
    for (uint32 x = 1; x < payload.Width(); ++x)
        largest = std::max(largest, std::abs(TestZoneTexels::Offset(payload, row + x) - TestZoneTexels::Offset(payload, row + x - 1)));
    return largest;
}
} // namespace

// A stroke that grows its auto zone dab by dab (the brush's path) keeps every texel the earlier
// dabs wrote: no height step along the stroke is larger than the dabs' own slope.
TEST(TerrainZoneAuthoring, AStrokeThatGrowsTheZoneKeepsEveryTexel)
{
    const ZoneAuthoringSettings s;
    constexpr float32 kRadius = 30.0f;
    constexpr float32 kStrength = 0.12f;
    constexpr float32 kStartX = -60.0f;
    constexpr float32 kEndX = -5.0f;
    constexpr float32 kZ = 40.0f;
    constexpr int kDabs = 44;

    ZoneFootprint fp = FitZoneToDab(kStartX, kZ, kRadius, s);
    TerrainZonePayload grown;
    grown.Allocate(ZonePayloadFormat::SculptOffsetR32F, PayloadDimForExtent(fp.ExtentX, s),
                   PayloadDimForExtent(fp.ExtentZ, s));
    for (int dab = 0; dab < kDabs; ++dab)
    {
        const float32 x = kStartX + (kEndX - kStartX) * static_cast<float32>(dab) / static_cast<float32>(kDabs - 1);
        const bool inside = std::abs(x - fp.CenterX) + kRadius <= fp.ExtentX
            && std::abs(kZ - fp.CenterZ) + kRadius <= fp.ExtentZ;
        if (!inside)
        {
            ZoneFootprint next = fp;
            ASSERT_TRUE(GrowZoneToDab(next, x, kZ, kRadius, s)) << "dab " << dab << " left the zone cap";
            grown = RegrowPayload(grown, fp, next, PayloadDimForExtent(next.ExtentX, s),
                                  PayloadDimForExtent(next.ExtentZ, s));
            fp = next;
        }
        LowerZoneDab(grown, fp, x, kZ, kRadius, kStrength);
    }

    // The same stroke in one zone that holds it from the first dab: no regrow.
    ZoneFootprint whole = FitZoneToDab(kStartX, kZ, kRadius, s);
    ASSERT_TRUE(GrowZoneToDab(whole, kEndX, kZ, kRadius, s));
    TerrainZonePayload reference;
    reference.Allocate(ZonePayloadFormat::SculptOffsetR32F, PayloadDimForExtent(whole.ExtentX, s),
                       PayloadDimForExtent(whole.ExtentZ, s));
    for (int dab = 0; dab < kDabs; ++dab)
    {
        const float32 x = kStartX + (kEndX - kStartX) * static_cast<float32>(dab) / static_cast<float32>(kDabs - 1);
        LowerZoneDab(reference, whole, x, kZ, kRadius, kStrength);
    }

    const float32 dabSlopeStep = LargestRowStep(reference, whole, kZ);
    ASSERT_GT(dabSlopeStep, 0.0f);
    EXPECT_LE(LargestRowStep(grown, fp, kZ), dabSlopeStep * 1.25f);
}

// A grown footprint keeps the texel lattice of the footprint it grew from: every old texel
// center is also a new texel center, so a regrow moves no sculpted value.
TEST(TerrainZoneAuthoring, GrowKeepsTheTexelLattice)
{
    const ZoneAuthoringSettings s;
    const ZoneFootprint before = FitZoneToDab(-60.3f, 40.1f, 30.0f, s);
    ZoneFootprint after = before;
    ASSERT_TRUE(GrowZoneToDab(after, -59.04f, 38.84f, 30.0f, s));
    ASSERT_GT(after.ExtentX, before.ExtentX);
    ASSERT_GT(after.ExtentZ, before.ExtentZ);

    const uint32 oldWidth = PayloadDimForExtent(before.ExtentX, s);
    const uint32 newWidth = PayloadDimForExtent(after.ExtentX, s);
    const uint32 newHeight = PayloadDimForExtent(after.ExtentZ, s);
    for (uint32 ox = 0; ox < oldWidth; ++ox)
    {
        const float32 worldX = before.CenterX - before.ExtentX
            + static_cast<float32>(ox) * 2.0f * before.ExtentX / static_cast<float32>(oldWidth - 1);
        const float32 worldZ = before.CenterZ - before.ExtentZ;
        float32 tx = 0.0f;
        float32 tz = 0.0f;
        WorldToPayloadTexel(after, newWidth, newHeight, worldX, worldZ, tx, tz);
        EXPECT_NEAR(tx, std::round(tx), 1e-3f) << "old texel " << ox;
        EXPECT_NEAR(tz, std::round(tz), 1e-3f);
    }
}

// A regrow between footprints of different texel spacing writes every new texel inside the
// old footprint: no texel keeps the zero of a fresh payload.
TEST(TerrainZoneAuthoring, RegrowAcrossSpacingsLeavesNoHole)
{
    // Two footprints off the texel lattice: the spacing changes from 0.5012 m to 0.4987 m.
    const ZoneFootprint oldFp{-49.894737f, 40.0f, 44.105263f, 34.0f};
    const ZoneFootprint newFp{-47.368421f, 40.0f, 46.631579f, 34.0f};
    constexpr uint32 kOldWidth = 177;
    constexpr uint32 kNewWidth = 188;
    constexpr uint32 kHeight = 9;
    TerrainZonePayload old;
    old.Allocate(ZonePayloadFormat::SculptOffsetR32F, kOldWidth, kHeight);
    TestZoneTexels::Fill<float32>(old, -1.0f);

    const TerrainZonePayload grown = RegrowPayload(old, oldFp, newFp, kNewWidth, kHeight);
    const float32 oldMaxX = oldFp.CenterX + oldFp.ExtentX;
    for (uint32 x = 0; x < kNewWidth; ++x)
    {
        const float32 worldX = newFp.CenterX - newFp.ExtentX
            + static_cast<float32>(x) * 2.0f * newFp.ExtentX / static_cast<float32>(kNewWidth - 1);
        if (worldX > oldMaxX)
            continue;
        EXPECT_EQ(TestZoneTexels::Offset(grown, static_cast<size_t>(kHeight / 2) * kNewWidth + x), -1.0f) << "texel " << x;
    }
}

// ---------------------------------------------------------------------------
// Service store: edit epoch + dirty accumulation + Play snapshot/restore.
// ---------------------------------------------------------------------------
TEST(TerrainZoneStore, EditEpochAndDirtyAccumulate)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID g = GUID::Generate();
    const uint64 epoch0 = svc.GetZonePayloadEditEpoch();

    svc.EnsureZonePayload(g, ZonePayloadFormat::SculptOffsetR32F, 16, 16);
    EXPECT_GT(svc.GetZonePayloadEditEpoch(), epoch0);

    const uint64 epoch1 = svc.GetZonePayloadEditEpoch();
    const uint64 ensured = svc.GetZonePayload(g)->DataVersion;
    svc.NotifyZonePayloadEdited(g, 2, 2, 5, 5);
    svc.NotifyZonePayloadEdited(g, 8, 8, 11, 11);
    EXPECT_GT(svc.GetZonePayloadEditEpoch(), epoch1);

    const TerrainZonePayload* p = svc.GetZonePayload(g);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->DataVersion, svc.GetZonePayloadEditEpoch());
    const TerrainService::ZonePayloadRepair repair = svc.ZonePayloadRepairSince(g, ensured);
    EXPECT_FALSE(repair.Whole);
    EXPECT_EQ(repair.Texels.MinX, 2);
    EXPECT_EQ(repair.Texels.MaxX, 11); // union of the two dabs

    EXPECT_TRUE(svc.ZonePayloadRepairSince(g, p->DataVersion).Texels.IsEmpty()) << "a reader of the last dab repairs nothing";
}

// SetZonePayload (undo/redo restore path): a newer version that logs the whole payload,
// so a reader before it repairs the whole footprint.
TEST(TerrainZoneStore, SetZonePayloadRestoresWholePayloadMonotonically)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID g = GUID::Generate();
    svc.EnsureZonePayload(g, ZonePayloadFormat::SculptOffsetR32F, 8, 8);
    svc.NotifyZonePayloadEdited(g, 0, 0, 4, 4);
    const uint64 vBefore = svc.GetZonePayload(g)->DataVersion;

    TerrainZonePayload restore = MakeRampPayload(8, 5.0f);
    const uint64 epoch = svc.GetZonePayloadEditEpoch();
    svc.SetZonePayload(g, restore);

    const TerrainZonePayload* p = svc.GetZonePayload(g);
    ASSERT_NE(p, nullptr);
    EXPECT_GT(p->DataVersion, vBefore);   // monotonic: the bake diff sees a change
    EXPECT_TRUE(svc.ZonePayloadRepairSince(g, vBefore).Texels.Contains({0, 0, 8, 8}));
    EXPECT_GT(svc.GetZonePayloadEditEpoch(), epoch);
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*p, 7), 5.0f); // ramp u=1 -> 5
}

TEST(TerrainZoneStore, PlaySnapshotRestoresPayload)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID g = GUID::Generate();
    svc.SeedZonePayloadForTests(g, MakeRampPayload(9, 4.0f));

    svc.SnapshotZonePayloadsForPlay();
    // Mutate during "Play".
    svc.EditZoneTexels(g)->Offset(0, 0) = 999.0f;
    svc.NotifyZonePayloadEdited(g, 0, 0, 1, 1);
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*svc.GetZonePayload(g), 0), 999.0f);

    const uint64 epochBefore = svc.GetZonePayloadEditEpoch();
    svc.RestoreZonePayloadsFromPlaySnapshot();
    EXPECT_FLOAT_EQ(TestZoneTexels::Offset(*svc.GetZonePayload(g), 0), 0.0f); // ramp u=0 -> 0
    EXPECT_GT(svc.GetZonePayloadEditEpoch(), epochBefore);    // bake re-reads
}

#if GE_DEBUG_INSTRUMENTATION
// The one-caller check (TerrainService::CallerScope). Each death test makes its service inside the
// statement that dies, so the home thread is the thread that runs the statement. The threadsafe style runs
// the statement in a new process on every platform, not in a fork of a process with threads.
#if GTEST_HAS_DEATH_TEST
namespace
{
// A death-test child has an uninitialized logger, so the check's message reaches no sink.
// Route it to stderr, which the death test matches.
void RouteLogsToStderrAndSuppressDialogs()
{
    TestUtils::SuppressCrtDialogsInDeathTestChild();
    Logger::Log::Initialize({Logger::LogLevel::Warning, false});
    auto sink = std::make_unique<Logger::CallbackSink>();
    sink->RegisterCallback([](const Logger::LogMessage& message) {
        std::fputs(message.Message.c_str(), stderr);
        std::fputc('\n', stderr);
    });
    Logger::Log::AddSink(std::move(sink));
}

// The rule and the fix that close the message of a checked call's abort.
const std::string kHomeThreadRule = "the zone store. Outside a system update, call the terrain service on the thread "
                                    "that created it, or hold a TerrainService::CallerScope around the calls";
} // namespace

TEST(TerrainOneCallerDeathTest, OverlappingCallersAreBothNamed)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            RouteLogsToStderrAndSuppressDialogs();
            TerrainService service;
            const TerrainService::CallerScope modifiers(&service, "TerrainModifiers");
            const TerrainService::CallerScope extraction(&service, "TerrainExtraction");
        },
        "caller scope TerrainExtraction opened while TerrainModifiers holds the heightmap cache and the zone store. "
        "One caller scope is open at a time; order the two systems with a dependency");
}

TEST(TerrainOneCallerDeathTest, WorkerCallInsideAScopeFails)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            RouteLogsToStderrAndSuppressDialogs();
            TerrainService service;
            const TerrainService::CallerScope modifiers(&service, "TerrainModifiers");
            std::thread worker([&service] { service.GetZonePayload(GUID::Generate()); });
            worker.join();
        },
        "GetZonePayload .no scope, not the home thread. while TerrainModifiers holds the heightmap cache and " +
            kHomeThreadRule);
}

// A scope is open on another thread and the home thread calls with no scope: the abort names both.
TEST(TerrainOneCallerDeathTest, AHomeThreadCallWhileAnotherThreadHoldsAScopeFails)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            RouteLogsToStderrAndSuppressDialogs();
            TerrainService service;
            std::promise<void> opened;
            std::promise<void> release;
            std::thread worker([&] {
                const TerrainService::CallerScope modifiers(&service, "TerrainModifiers");
                opened.set_value();
                release.get_future().wait();
            });
            opened.get_future().wait();
            (void)service.GetZonePayload(GUID::Generate());
            release.set_value();
            worker.join();
        },
        "GetZonePayload .no scope, home thread. while TerrainModifiers holds the heightmap cache and " +
            kHomeThreadRule);
}

// With no scope open, a call from a thread that is not the home thread fails.
TEST(TerrainOneCallerDeathTest, AnUnscopedCallOffTheHomeThreadFails)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            RouteLogsToStderrAndSuppressDialogs();
            TerrainService service;
            std::thread other([&service] { (void)service.GetZonePayload(GUID::Generate()); });
            other.join();
        },
        "GetZonePayload .no scope, not the home thread. while the home thread holds the heightmap cache and " +
            kHomeThreadRule);
}

// A reader is checked too: another caller can change the map it reads.
TEST(TerrainOneCallerDeathTest, WorkerReadInsideAScopeFails)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            RouteLogsToStderrAndSuppressDialogs();
            TerrainService service;
            const TerrainService::CallerScope modifiers(&service, "TerrainModifiers");
            std::thread worker([&service] { (void)service.GetHeightmapContentVersion(GUID::Generate()); });
            worker.join();
        },
        "GetHeightmapContentVersion .no scope, not the home thread. while TerrainModifiers holds the heightmap cache "
        "and " +
            kHomeThreadRule);
}

// A texel writer is a store call: it can replace the payload's table. A worker with no scope fails.
TEST(TerrainOneCallerDeathTest, ATexelWriterOffTheScopeThreadFails)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(
        {
            RouteLogsToStderrAndSuppressDialogs();
            TerrainService service;
            const TerrainService::CallerScope modifiers(&service, "TerrainModifiers");
            std::thread worker([&service] { (void)service.EditZoneTexels(GUID::Generate()); });
            worker.join();
        },
        "EditZoneTexels .no scope, not the home thread. while TerrainModifiers holds the heightmap cache and " +
            kHomeThreadRule);
}
#endif

// Callers in turn pass: the home thread, a scope on the home thread, a scope on another thread,
// then the home thread again after that scope closed.
TEST(TerrainOneCaller, CallersInTurnPass)
{
    TerrainService service;
    const GUID payload = GUID::Generate();
    EXPECT_EQ(service.GetZonePayload(payload), nullptr);
    {
        const TerrainService::CallerScope extraction(&service, "TerrainExtraction");
        EXPECT_EQ(service.GetZonePayload(payload), nullptr);
    }
    std::thread worker([&service, payload] {
        const TerrainService::CallerScope modifiers(&service, "TerrainModifiers");
        service.EnsureZonePayload(payload, ZonePayloadFormat::PaintMaskR8, 2, 2);
    });
    worker.join();
    EXPECT_NE(service.GetZonePayload(payload), nullptr);
}
#endif

// A full bake under a sculpt zone and a paint zone on a world with a job pool, as the scheduler runs it:
// the update runs on a pool worker and its row bands run on the pool. Where the one-caller check is on,
// a band that calls the heightmap cache or the zone store aborts.
TEST(TerrainOneCaller, APooledFullBakeOfBothZoneKindsRunsItsBandsOnWorkers)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    constexpr uint32 kDim = 513; // 263,169 samples: above the parallel bake threshold
    constexpr float32 kDimSpacing = kWorldSize / static_cast<float32>(kDim - 1);
    Terrain::TerrainConfig cfg = MakeTestConfig();
    cfg.HeightmapWidth = kDim;
    cfg.HeightmapHeight = kDim;
    const TerrainHandle handle = svc.CreateTerrain(cfg);
    auto* data = svc.GetTerrainData(handle);
    FillHeightfieldBaseRegion(data->Heightfield, Components::TerrainBaseSource::Flat, nullptr, 0, 0,
                              static_cast<int32>(kDim) - 1, static_cast<int32>(kDim) - 1);
    data->MarkFullDirty();
    svc.RebuildQuadtree(handle);
    data->ResetSplatmapAndCommitRange();

    const GUID sculpt = GUID::Generate();
    svc.SeedZonePayloadForTests(sculpt, MakeRampPayload(33, 64.0f)); // offset(u) = 64*u world units
    TerrainZonePayload mask;
    mask.Allocate(ZonePayloadFormat::PaintMaskR8, 33, 33);
    TestZoneTexels::Fill(mask, static_cast<uint8>(255));
    const GUID paint = GUID::Generate();
    svc.SeedZonePayloadForTests(paint, std::move(mask));

    // Declared before the pool: the job can still be inside set_value() after the wait returns.
    std::promise<void> started;
    JobSystem::WorkStealingThreadPool pool(4);
    ECS::World world;
    world.SetJobSystem(&pool);
    EnableZoneLifecycle(world);
    CreateFlatTerrainEntity(world, handle, Components::TerrainBaseSource::Flat);
    CreateSculptZone(world, sculpt, 32.0f, 32.0f, MakeYRotScaleXf(-60.0f, 0.0f, 0.0f, 1.0f, 1.0f));
    const auto paintZone = world.CreateEntity();
    Components::TerrainPaintZone zone{};
    zone.ExtentX = 24.0f;
    zone.ExtentZ = 24.0f;
    zone.Falloff = 0.0f;
    zone.Priority = 1000.0f;
    zone.LayerIndex = 2; // dirt
    zone.Strength = 1.0f;
    zone.PayloadRef.Set(paint);
    world.AddComponentImmediate<Components::TerrainPaintZone>(paintZone, zone);
    world.AddComponentImmediate<Components::WorldTransform>(paintZone,
                                                            MakeYRotScaleXf(60.0f, 0.0f, 0.0f, 1.0f, 1.0f));

    TerrainModifierSystem system;
    JobSystem::JobCounter counter;
    auto workerStarted = started.get_future();
    pool.Run(
        [&]() {
            started.set_value();
            system.Update(world, 1.0f / 60.0f); // the first bake of an open: full
        },
        counter);
    workerStarted.wait();
    pool.Wait(counter);

    // The splat pass bakes last. Its rows go in SplatBandRows bands, and a short last band joins the band
    // before it. The count follows that rule, and the pool must split the pass into more than one band.
    const auto splatBandRows = static_cast<uint32>(SplatBandRows(SurfaceRuleBorderRadius(kDimSpacing)));
    ASSERT_EQ(data->SplatmapHeight, kDim);
    EXPECT_EQ(system.GetLastBakeBandCountForTests(), kDim / splatBandRows);
    EXPECT_GT(system.GetLastBakeBandCountForTests(), 1u) << "the pool ran the splat pass as one band";
    // The sculpt zone's center: u=0.5 -> offset 32 -> 32/64 = 0.5.
    const uint32 sculptX = static_cast<uint32>(std::lround((-60.0f - kOrigin) / kDimSpacing));
    const uint32 centerZ = static_cast<uint32>(std::lround(-kOrigin / kDimSpacing));
    EXPECT_NEAR(data->Heightfield.GetSample(sculptX, centerZ), 0.5f, 1e-3f);
    // The paint zone's center: layer 2 (dirt) gains a large share of the weight.
    const float32 splatPerMeter = static_cast<float32>(data->SplatmapWidth - 1) / kWorldSize;
    const size_t paintX = static_cast<size_t>(std::lround((60.0f - kOrigin) * splatPerMeter));
    const size_t paintZ = static_cast<size_t>(std::lround(-kOrigin * splatPerMeter));
    const size_t texel = (paintZ * data->SplatmapWidth + paintX) * 4;
    ASSERT_LT(texel + 3, data->Splatmap.size());
    EXPECT_GT(data->Splatmap[texel + 2], 100);
}
