// The GPU height bake's refusal report: which modifier keeps a tiled terrain's height bake on the CPU,
// and why. Each test bakes a resident tiled terrain through TerrainModifierSystem::Update and reads
// the report it records. A modifier with several refusals reports the first in the packer's order.
// The packer writes a noise row in cycles per meter.

#include <gtest/gtest.h>

#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/TerrainGpuBake.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainTestHelpers.h"

#include <algorithm>
#include <cmath>
#include <limits>

using namespace GameEngine;
using namespace GameEngine::TerrainECS;

namespace
{

using Reason = GpuHeightBakeRefusalReason;
using Components::TerrainModifierBlend;

constexpr float32 kTileWorld = 1024.0f;
constexpr float32 kHeightScale = 64.0f;

// One resident tiled terrain of one tile and its entity. The GPU bake's own checks on the terrain
// pass, so the modifiers decide the path.
class TerrainGpuBakeRefusal : public ::testing::Test
{
protected:
    void SetUp() override
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
        if (SplineECS::SplineService::IsInitialized())
            SplineECS::SplineService::Shutdown();
        SplineECS::SplineService::Initialize();
        SetGpuHeightBakeEnabledForTests(1);

        TiledTerrainConfig config{};
        config.Base = TerrainTests::GeneratedNoiseBase();
        config.WorldSizeX = kTileWorld;
        config.WorldSizeZ = kTileWorld;
        config.HeightScale = kHeightScale;
        config.SamplesPerMeter = 1.0f;
        m_Handle = TerrainService::Get().CreateTiledTerrain(config);
        TerrainService::Get().LoadTile(m_Handle, TileCoord{0, 0})->LodState = TileLodState::Full;
        Tiled()->AtlasGpuBakeEligible = true;

        EnableTerrainModifierLifecycleEvents(m_World);
        m_TerrainEntity = m_World.CreateEntity();
        Components::Terrain terrain{};
        terrain.SizeX = kTileWorld;
        terrain.SizeZ = kTileWorld;
        terrain.HeightScale = kHeightScale;
        terrain.TiledTerrainHandle = m_Handle.Index;
        terrain.TiledTerrainGeneration = m_Handle.Generation;
        m_World.AddComponentImmediate<Components::Terrain>(m_TerrainEntity, terrain);
        m_World.AddComponentImmediate<Components::WorldTransform>(m_TerrainEntity, Components::WorldTransform{});
    }

    void TearDown() override
    {
        SetGpuHeightBakeEnabledForTests(-1);
        SplineECS::SplineService::Shutdown();
        TerrainService::Shutdown();
    }

    TiledTerrainData* Tiled() { return TerrainService::Get().GetTiledTerrainData(m_Handle); }

    // A circle volume at `priority` with no effects.
    ECS::EntityHandle Circle(float32 priority)
    {
        const ECS::EntityHandle e = m_World.CreateEntity();
        Components::TerrainModifierVolume volume{};
        volume.Shape = Components::TerrainVolumeShape::Circle;
        volume.Radius = 40.0f;
        volume.Falloff = 8.0f;
        volume.Priority = priority;
        m_World.AddComponentImmediate<Components::TerrainModifierVolume>(e, volume);
        Components::WorldTransform transform{};
        transform.Position.X = 500.0;
        transform.Position.Z = 500.0;
        m_World.AddComponentImmediate<Components::WorldTransform>(e, transform);
        return e;
    }

    // A circle volume at `priority` with one flatten.
    ECS::EntityHandle Flatten(float32 priority, TerrainModifierBlend blend, bool fromVolume = false)
    {
        const ECS::EntityHandle e = Circle(priority);
        Components::TerrainFlattenEffect flatten{};
        flatten.Blend = blend;
        flatten.UseVolumeHeight = fromVolume;
        flatten.TargetHeight = 12.0f;
        m_World.AddComponentImmediate<Components::TerrainFlattenEffect>(e, flatten);
        return e;
    }

    // A spline path volume at `priority` with an Average flatten from the volume and a ground claim:
    // the pieces a recipe road provisions.
    ECS::EntityHandle Road(float32 priority)
    {
        auto& splines = SplineECS::SplineService::Get();
        const SplineECS::SplineHandle spline = splines.CreateSpline(Spline::SplineType::CatmullRom, false);
        for (int point = 0; point < 4; ++point)
            splines.GetSplineData(spline)->AddPoint(
                Mathematics::Vector3(300.0f + 100.0f * static_cast<float32>(point), 0.0f, 400.0f), 12.0f);
        splines.RebuildCache(spline);
        const ECS::EntityHandle e = m_World.CreateEntity();
        Components::SplineComponent splineComponent{};
        splineComponent.SplineDataIndex = spline.Index();
        splineComponent.SplineDataGeneration = spline.Generation();
        m_World.AddComponentImmediate<Components::SplineComponent>(e, splineComponent);
        Components::TerrainModifierVolume volume{};
        volume.Shape = Components::TerrainVolumeShape::SplinePath;
        volume.Falloff = 6.0f;
        volume.Priority = priority;
        m_World.AddComponentImmediate<Components::TerrainModifierVolume>(e, volume);
        Components::TerrainFlattenEffect flatten{};
        flatten.Blend = TerrainModifierBlend::Average;
        flatten.UseVolumeHeight = true;
        m_World.AddComponentImmediate<Components::TerrainFlattenEffect>(e, flatten);
        m_World.AddComponentImmediate<Components::TerrainGroundClaimEffect>(e, Components::TerrainGroundClaimEffect{});
        m_World.AddComponentImmediate<Components::WorldTransform>(e, Components::WorldTransform{});
        return e;
    }

    // One engine tick: the lifecycle swap, then the modifier bake.
    const TerrainHeightBakeReport& Bake()
    {
        m_World.SwapLifecycleEvents();
        m_System.Update(m_World, 1.0f / 60.0f);
        return Tiled()->HeightBakeReport;
    }

    // Bakes, expects `volume` to hold the refusal for `reason`, then destroys it.
    void ExpectRefusalThenRemove(ECS::EntityHandle volume, Reason reason)
    {
        const TerrainHeightBakeReport& report = Bake();
        EXPECT_EQ(report.ModifierRefusal, (GpuHeightBakeRefusal{reason, volume})) << GpuHeightBakeRefusalName(reason);
        m_World.DestroyEntityImmediate(volume);
    }

    ECS::World m_World;
    TerrainModifierSystem m_System;
    ECS::EntityHandle m_TerrainEntity{};

private:
    TiledTerrainHandle m_Handle{};
};

} // namespace

// A circle with a Set flatten packs: the bake takes the GPU path and records no refusal.
TEST_F(TerrainGpuBakeRefusal, AnExpressibleCircleBakesOnTheGpu)
{
    Flatten(0.0f, TerrainModifierBlend::Set);
    const TerrainHeightBakeReport& report = Bake();
    EXPECT_EQ(report.Path, TerrainHeightBakePath::Gpu);
    EXPECT_EQ(report.FirstRefusal(), GpuHeightBakeRefusal{});
    EXPECT_EQ(report.OtherModifierRefusals, 0u);
}

// The pieces a recipe road provisions: the shape is checked first, so the road reports it.
TEST_F(TerrainGpuBakeRefusal, ARecipeRoadReportsItsSplineShape)
{
    const ECS::EntityHandle road = Road(0.0f);
    const TerrainHeightBakeReport& report = Bake();
    EXPECT_EQ(report.Path, TerrainHeightBakePath::Cpu);
    EXPECT_EQ(report.ModifierRefusal, (GpuHeightBakeRefusal{Reason::SplineShape, road}));
}

// One refusal per check, each volume holding every later check armed too, so a reordered check fails.
TEST_F(TerrainGpuBakeRefusal, EachCheckReportsItsReasonInOrder)
{
    const ECS::EntityHandle global = Flatten(0.0f, TerrainModifierBlend::Average, true);
    m_World.GetComponentForWrite<Components::TerrainModifierVolume>(global)->Shape =
        Components::TerrainVolumeShape::Global;
    m_World.GetComponentForWrite<Components::TerrainModifierVolume>(global)->FalloffInward = 2.0f;
    ExpectRefusalThenRemove(global, Reason::GlobalVolume);

    const ECS::EntityHandle feathered = Flatten(0.0f, TerrainModifierBlend::Average, true);
    m_World.GetComponentForWrite<Components::TerrainModifierVolume>(feathered)->FalloffInward = 2.0f;
    ExpectRefusalThenRemove(feathered, Reason::InwardFeatherOrWeight);

    const ECS::EntityHandle weighted = Flatten(0.0f, TerrainModifierBlend::Average, true);
    m_World.GetComponentForWrite<Components::TerrainModifierVolume>(weighted)->Weight = 0.5f;
    ExpectRefusalThenRemove(weighted, Reason::InwardFeatherOrWeight);

    ExpectRefusalThenRemove(Flatten(0.0f, TerrainModifierBlend::Average, true), Reason::PooledBlend);

    const ECS::EntityHandle fromVolume = Flatten(0.0f, TerrainModifierBlend::Set, true);
    m_World.AddComponentImmediate<Components::TerrainGroundClaimEffect>(fromVolume,
                                                                       Components::TerrainGroundClaimEffect{});
    ExpectRefusalThenRemove(fromVolume, Reason::HeightFromVolume);

    const ECS::EntityHandle eroded = Circle(0.0f);
    Components::TerrainNoiseEffect noise{};
    noise.Blend = TerrainModifierBlend::Add;
    noise.ErosionStrength = 0.5f;
    m_World.AddComponentImmediate<Components::TerrainNoiseEffect>(eroded, noise);
    ExpectRefusalThenRemove(eroded, Reason::Erosion);

    const ECS::EntityHandle claimed = Flatten(0.0f, TerrainModifierBlend::Set);
    m_World.AddComponentImmediate<Components::TerrainGroundClaimEffect>(claimed, Components::TerrainGroundClaimEffect{});
    ExpectRefusalThenRemove(claimed, Reason::GroundClaim);
}

// The kernel evaluates a sample past the near band (16,384 m from the frame's anchor) in the modifier's own frame, as
// the CPU bake does, so a footprint that leaves the band bakes on the GPU.
TEST_F(TerrainGpuBakeRefusal, AFootprintPastTheNearBandBakesOnTheGpu)
{
    const ECS::EntityHandle circle = Flatten(0.0f, TerrainModifierBlend::Set);
    // The box reaches 16,337 + 40 + 8 m: past the bound on both axes.
    m_World.GetComponentForWrite<Components::WorldTransform>(circle)->Position.X = 16337.0;
    m_World.GetComponentForWrite<Components::WorldTransform>(circle)->Position.Z = -16337.0;
    const TerrainHeightBakeReport& report = Bake();
    EXPECT_EQ(report.Path, TerrainHeightBakePath::Gpu);
    EXPECT_EQ(report.FirstRefusal(), GpuHeightBakeRefusal{});
}

// A row holds the modifier's own frame, the sector of its exact position, and each tile request holds its exact first
// sample and the next tile's first sample split on the sector grid: the kernel reads a sample past the near band from
// the row's frame and the split of the nearer of the two.
TEST_F(TerrainGpuBakeRefusal, ARowHoldsItsOwnFrameAndATileItsExactFirstSampleAndTheNextTiles)
{
    const ECS::EntityHandle circle = Flatten(0.0f, TerrainModifierBlend::Set);
    m_World.GetComponentForWrite<Components::WorldTransform>(circle)->Position.X = 20000.3;
    m_World.GetComponentForWrite<Components::WorldTransform>(circle)->Position.Z = -20000.7;
    ASSERT_EQ(Bake().Path, TerrainHeightBakePath::Gpu);
    const GpuHeightBakeBatch& batch = Tiled()->GpuBakeBatch;
    ASSERT_EQ(batch.Modifiers.size(), 1u);
    const ModifierGpu& row = batch.Modifiers[0];
    EXPECT_EQ(row.CenterX, static_cast<float32>(20000.3));
    EXPECT_EQ(row.HasOwnFrame, 1u);
    // Sector 20 on X and -20 on Z: anchors at 20,480 m and -20,480 m.
    EXPECT_EQ(row.OwnSectorX, 20);
    EXPECT_EQ(row.OwnSectorZ, -20);
    EXPECT_EQ(row.OwnCenterX, static_cast<float32>(20000.3 - 20480.0));
    EXPECT_EQ(row.OwnCenterZ, static_cast<float32>(-20000.7 + 20480.0));
    ASSERT_FALSE(batch.Tiles.empty());
    // The one tile of the 1,024 m terrain centered on the origin starts at (-512, -512), in sector 0.
    const GpuSectorSplit& origin = batch.Tiles[0].ExactOrigin;
    EXPECT_EQ(origin.SectorX, 0);
    EXPECT_EQ(origin.SectorZ, 0);
    EXPECT_EQ(origin.LocalX, -512.0f);
    EXPECT_EQ(origin.LocalZ, -512.0f);
    // The next tile starts at (512, 512): the half-sector edge carries into sector 1, 512 m before its origin.
    const GpuSectorSplit& end = batch.Tiles[0].ExactEnd;
    EXPECT_EQ(end.SectorX, 1);
    EXPECT_EQ(end.SectorZ, 1);
    EXPECT_EQ(end.LocalX, -512.0f);
    EXPECT_EQ(end.LocalZ, -512.0f);
}

// The first modifier in priority order holds the refusal; an expressible modifier before it refuses
// nothing, and each refusing effect after it counts once.
TEST_F(TerrainGpuBakeRefusal, TheFirstRefusingModifierIsReportedAndTheOthersCounted)
{
    Flatten(0.0f, TerrainModifierBlend::Set);
    const ECS::EntityHandle pooled = Flatten(1.0f, TerrainModifierBlend::Average);
    Flatten(2.0f, TerrainModifierBlend::Average);
    Road(3.0f);
    const TerrainHeightBakeReport& report = Bake();
    EXPECT_EQ(report.Path, TerrainHeightBakePath::Cpu);
    EXPECT_EQ(report.ModifierRefusal, (GpuHeightBakeRefusal{Reason::PooledBlend, pooled}));
    EXPECT_EQ(report.OtherModifierRefusals, 2u) << "the second Average circle and the road";
}

// A new decision increases the revision once; a bake that decides the same keeps it.
TEST_F(TerrainGpuBakeRefusal, TheRevisionMovesOnlyWhenTheDecisionChanges)
{
    const ECS::EntityHandle circle = Flatten(0.0f, TerrainModifierBlend::Set);
    const uint32 first = Bake().Revision;
    m_World.GetComponentForWrite<Components::TerrainModifierVolume>(circle)->Radius = 60.0f;
    EXPECT_EQ(Bake().Revision, first) << "an edit that keeps the GPU path";
    m_World.GetComponentForWrite<Components::TerrainFlattenEffect>(circle)->Blend = TerrainModifierBlend::Average;
    const TerrainHeightBakeReport& report = Bake();
    EXPECT_EQ(report.Revision, first + 1u);
    EXPECT_EQ(report.ModifierRefusal.Reason, Reason::PooledBlend);
}

// A reason on the terrain itself is the refusal a reader acts on; the modifier refusal stays in the
// report.
TEST_F(TerrainGpuBakeRefusal, ATerrainGateIsTheFirstRefusal)
{
    const ECS::EntityHandle road = Road(0.0f);
    Tiled()->AtlasGpuBakeEligible = false;
    const TerrainHeightBakeReport& report = Bake();
    EXPECT_EQ(report.Path, TerrainHeightBakePath::Cpu);
    EXPECT_EQ(report.FirstRefusal(), (GpuHeightBakeRefusal{Reason::TextureLayout, ECS::EntityHandle{}}));
    EXPECT_EQ(report.ModifierRefusal, (GpuHeightBakeRefusal{Reason::SplineShape, road}));
}

// The kernel divides every effect value by the height scale. So a scale the bake cannot divide by keeps the bake on
// the CPU, where the heights stay finite. Each refusal follows a GPU bake at a normal scale, so a stale report fails.
TEST_F(TerrainGpuBakeRefusal, AHeightScaleTheBakeCannotDivideByKeepsTheBakeOnTheCpu)
{
    Flatten(0.0f, TerrainModifierBlend::Set);
    for (const float32 heightScale : {std::numeric_limits<float32>::denorm_min(), 0.0f})
    {
        m_World.GetComponentForWrite<Components::Terrain>(m_TerrainEntity)->HeightScale = kHeightScale;
        ASSERT_EQ(Bake().Path, TerrainHeightBakePath::Gpu) << "the control at height scale " << kHeightScale;

        m_World.GetComponentForWrite<Components::Terrain>(m_TerrainEntity)->HeightScale = heightScale;
        const TerrainHeightBakeReport& report = Bake();
        EXPECT_EQ(report.Path, TerrainHeightBakePath::Cpu) << "height scale " << heightScale;
        EXPECT_EQ(report.FirstRefusal(), (GpuHeightBakeRefusal{Reason::HeightScale, ECS::EntityHandle{}}))
            << "height scale " << heightScale;
        const TerrainTileData& tile = *Tiled()->Tiles.at(TileCoord{0, 0});
        ASSERT_TRUE(tile.ModifiersApplied) << "height scale " << heightScale;
        const float32* samples = tile.Heightfield().GetRawSamples();
        const auto notFinite = std::count_if(samples, samples + tile.Heightfield().GetSampleCount(),
                                             [](float32 h) { return !std::isfinite(h); });
        EXPECT_EQ(notFinite, 0) << "samples that are not finite at height scale " << heightScale;
    }
}

// A Noise effect packs its Feature Size into the kernel's row as cycles per meter, the float the CPU
// bake multiplies a world position by.
TEST_F(TerrainGpuBakeRefusal, ANoisePacksItsFeatureSizeAsCyclesPerMeter)
{
    const ECS::EntityHandle volume = Circle(0.0f);
    Components::TerrainNoiseEffect noise{};
    noise.FeatureSize = 40.0f;
    m_World.AddComponentImmediate<Components::TerrainNoiseEffect>(volume, noise);
    ASSERT_EQ(Bake().Path, TerrainHeightBakePath::Gpu);
    const std::vector<ModifierGpu>& rows = Tiled()->GpuBakeBatch.Modifiers;
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].Type, static_cast<uint32>(ModifierGpuType::Noise));
    EXPECT_EQ(rows[0].NoiseFreqOrTarget, 1.0f / 40.0f);
}
