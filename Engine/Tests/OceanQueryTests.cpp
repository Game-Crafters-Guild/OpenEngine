#include "AssetCore/AssetEvents.h"
#include "AssetCore/AssetTypes.h"
#include "Assets/AssetManager.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Assets/TextureAsset.h"
#include "Assets/TextureCook.h"
#include "Core/Application.h"
#include "Core/Engine.h"

#include "Ocean/OceanAssetCache.h"
#include "Ocean/OceanDepthCacheAsset.h"
#include "Ocean/OceanCollisionProvider.h"
#include "Ocean/OceanFFTCollisionAsset.h"
#include "Ocean/OceanGPUQuery.h"
#include "Ocean/OceanInputDrawSource.h"
#include "Ocean/OceanPreset/OceanPresetAsset.h"
#include "Ocean/OceanQuery.h"
#include "Ocean/OceanRayTrace.h"
#include "Ocean/OceanRenderFeature.h"
#include "OceanRingMesh.h"
#include "Ocean/OceanSeaLevel.h"
#include "Ocean/OceanSeabedDepth.h"
#include "OceanSeabed/OceanSeabedVisibilityInternal.h"
#include "Ocean/OceanSimulationDemand.h"
#include "Ocean/OceanSettingsAsset.h"
#include "Ocean/OceanLightShafts.h"
#include "Ocean/OceanRecentMaximum.h"
#include "Ocean/OceanTime.h"
#include "Ocean/OceanUnderwater.h"
#include "Ocean/OceanValidation.h"
#include "Ocean/OceanWaterMaterial.h"
#include "Ocean/Systems/OceanExtractionSystem.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/WindFieldPublisher.h"
#include "Components/Rendering/WindVolume.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Spline/SplineComponent.h"
#include "FileSystem/SharedFileRead.h"
#include "Image/Encode.h"
#include "Components/Transform.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/VectorOps.h"
#include "OceanWaterVelocity.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "SplineECS/SplineService.h"
#include "DeathTestChild.h"
#include "EngineLogCapture.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"

#include <gtest/gtest.h>

#include <fstream>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <future>
#include <limits>
#include <memory>
#include <new>
#include <numbers>
#include <thread>
#include <vector>

namespace GameEngine::Ocean
{
// The input frame of the last update: the records that the extraction gives the simulations.
struct OceanExtractionSystemTestAccess
{
    static const OceanInputRegistryFrame& Inputs(const OceanExtractionSystem& system) { return system.m_Inputs; }
};

namespace
{

// OceanSurface.SubSurfaceDepthMax's default: the depth where shallow terms saturate.
constexpr float32 kDepthBandSaturationMeters = 10.0f;

struct SlopedFloor
{
    float32 Base = 0.0f;
    float32 SlopeX = 0.0f;
    float32 SlopeZ = 0.0f;
};

bool SampleSlopedFloor(float32 worldX, float32 worldZ, float32& outFloorY, void* userData)
{
    const auto* floor = static_cast<const SlopedFloor*>(userData);
    if (!floor)
        return false;
    outFloorY = floor->Base + worldX * floor->SlopeX + worldZ * floor->SlopeZ;
    return true;
}

bool SamplePeriodicCollision(uint32, float32 time, float32 worldX, float32 worldZ,
                             OceanFFTDisplacementSample& out, void* userData)
{
    const float32 period = userData ? *static_cast<const float32*>(userData) : 8.0f;
    constexpr float32 kTurn = 2.0f * std::numbers::pi_v<float>;
    const float32 phase = kTurn * (worldX + 0.25f * worldZ) / period +
                          kTurn * time;
    out.X = 0.0f;
    out.Y = std::sin(phase);
    out.Z = 0.0f;
    return true;
}

TEST(OceanQueryTests, AnalyticSampleDefaultsToSeaLevel)
{
    OceanParamsGPU params{};
    params.SeaLevel = 12.5f;

    const OceanSurfaceSample sample = SampleOceanSurfaceAnalytic(params, {4.0, 0.0, -2.0});

    EXPECT_TRUE(sample.Valid);
    EXPECT_EQ(sample.Source, OceanQuerySource::AnalyticGerstner);
    EXPECT_FLOAT_EQ(sample.Height, 12.5f);
    EXPECT_EQ(sample.PositionWS.X, 4.0);
    EXPECT_EQ(sample.PositionWS.Y, 12.5);
    EXPECT_EQ(sample.PositionWS.Z, -2.0);
    EXPECT_FLOAT_EQ(sample.NormalWS[0], 0.0f);
    EXPECT_FLOAT_EQ(sample.NormalWS[1], 1.0f);
    EXPECT_FLOAT_EQ(sample.NormalWS[2], 0.0f);
    EXPECT_FLOAT_EQ(sample.DisplacementWS[1], 0.0f);
}

TEST(OceanQueryTests, AnalyticSampleReportsWaveHeight)
{
    OceanParamsGPU params{};
    params.SeaLevel = 2.0f;
    params.GerstnerWaveCount = 1;
    params.Waves[0].DirectionX = 1.0f;
    params.Waves[0].DirectionZ = 0.0f;
    params.Waves[0].Amplitude = 3.0f;
    params.Waves[0].Wavelength = 4.0f;
    params.Waves[0].Speed = 1.0f;

    const OceanSurfaceSample sample = SampleOceanSurfaceAnalytic(params, {1.0, 0.0, 0.0});

    EXPECT_TRUE(sample.Valid);
    EXPECT_NEAR(sample.Height, 5.0f, 1e-4f);
    EXPECT_NEAR(sample.DisplacementWS[1], 3.0f, 1e-4f);
}

TEST(OceanQueryTests, AnalyticSampleReportsHorizontalDisplacement)
{
    OceanParamsGPU params{};
    params.SeaLevel = 2.0f;
    params.ChoppyScale = 1.0f;
    params.GerstnerWaveCount = 1;
    params.Waves[0].DirectionX = 1.0f;
    params.Waves[0].DirectionZ = 0.0f;
    params.Waves[0].Amplitude = 3.0f;
    params.Waves[0].Wavelength = 4.0f;
    params.Waves[0].Steepness = 0.5f;
    params.Waves[0].Speed = 1.0f;

    const OceanSurfaceSample sample = SampleOceanSurfaceAnalytic(params, {0.0, 0.0, 0.0});

    EXPECT_TRUE(sample.Valid);
    EXPECT_NEAR(sample.Height, 2.0f, 1e-4f);
    EXPECT_NEAR(sample.DisplacementWS[0], 1.5f, 1e-4f);
    EXPECT_NEAR(sample.DisplacementWS[1], 0.0f, 1e-4f);
    EXPECT_NEAR(sample.DisplacementWS[2], 0.0f, 1e-4f);
    EXPECT_NEAR(sample.PositionWS.X, 1.5, 1e-4);
    EXPECT_NEAR(sample.PositionWS.Y, 2.0, 1e-4);
    EXPECT_NEAR(sample.PositionWS.Z, 0.0, 1e-4);
}

TEST(OceanQueryTests, AnalyticNormalIsUnitLength)
{
    OceanParamsGPU params{};
    params.GerstnerWaveCount = 1;
    params.Waves[0].DirectionX = 0.6f;
    params.Waves[0].DirectionZ = 0.8f;
    params.Waves[0].Amplitude = 1.25f;
    params.Waves[0].Wavelength = 9.0f;
    params.Waves[0].Speed = 1.0f;

    const OceanSurfaceSample sample = SampleOceanSurfaceAnalytic(params, {2.0, 0.0, 3.0});
    const float32 len = sample.NormalWS.Length();

    EXPECT_TRUE(sample.Valid);
    EXPECT_NEAR(len, 1.0f, 1e-4f);
}

TEST(OceanQueryTests, AnalyticBatchMatchesSingleSamples)
{
    OceanParamsGPU params{};
    params.SeaLevel = -1.0f;
    params.GerstnerWaveCount = 1;
    params.Waves[0].DirectionX = 1.0f;
    params.Waves[0].DirectionZ = 0.0f;
    params.Waves[0].Amplitude = 2.0f;
    params.Waves[0].Wavelength = 8.0f;
    params.Waves[0].Speed = 1.0f;

    Mathematics::WorldPosition points[3] = {{0.0, 0.0, 0.0}, {2.0, 0.0, 0.0}, {4.0, 0.0, 1.0}};
    OceanSurfaceSample samples[3]{};
    SampleOceanSurfaceAnalyticBatch(params, points, 3, samples);

    for (uint32 i = 0; i < 3; ++i)
    {
        const OceanSurfaceSample single = SampleOceanSurfaceAnalytic(params, points[i]);
        EXPECT_TRUE(samples[i].Valid);
        EXPECT_EQ(samples[i].Source, OceanQuerySource::AnalyticGerstner);
        EXPECT_NEAR(samples[i].Height, single.Height, 1e-5f);
        EXPECT_NEAR(samples[i].NormalWS[0], single.NormalWS[0], 1e-5f);
        EXPECT_NEAR(samples[i].NormalWS[1], single.NormalWS[1], 1e-5f);
        EXPECT_NEAR(samples[i].NormalWS[2], single.NormalWS[2], 1e-5f);
    }
}

TEST(OceanQueryTests, RenderFeatureUsesAnalyticFallbackBeforeFftReadback)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    OceanParamsGPU params{};
    params.SeaLevel = 2.0f;
    params.GerstnerWaveCount = 1u;
    params.Waves[0].DirectionX = 1.0f;
    params.Waves[0].Amplitude = 3.0f;
    params.Waves[0].Wavelength = 4.0f;
    params.Waves[0].Speed = 1.0f;
    feature.SetParams(params);

    const OceanSurfaceSample sample = feature.SampleSurface({1.0, 0.0, 0.0});
    EXPECT_TRUE(sample.Valid);
    EXPECT_EQ(sample.Source, OceanQuerySource::AnalyticGerstner);
    EXPECT_NEAR(sample.Height, 5.0f, 1e-4f);
}

TEST(OceanQueryTests, DynamicWaveQuiescenceAdvancesOnlyWithSimulationTime)
{
    OceanDynWaves waves;
    OceanWaveImpulseGPU impulse{};
    impulse.CenterRadiusAmp[2] = 1.0f;
    impulse.CenterRadiusAmp[3] = 1.0f;

    waves.SetFrameInputs(&impulse, 1u, 4.0f, 0.2f, 1.0f / 60.0f);
    EXPECT_FALSE(waves.IsQuiescent());

    // Paused/fixed ocean time must preserve the disturbance indefinitely.
    for (uint32 i = 0u; i < 1200u; ++i)
        waves.SetFrameInputs(nullptr, 0u, 4.0f, 0.2f, 0.0f);
    EXPECT_FALSE(waves.IsQuiescent());

    for (uint32 i = 0u; i < 29u; ++i)
        waves.SetFrameInputs(nullptr, 0u, 4.0f, 0.2f, 1.0f);
    EXPECT_FALSE(waves.IsQuiescent());
    waves.SetFrameInputs(nullptr, 0u, 4.0f, 0.2f, 1.0f);
    EXPECT_TRUE(waves.IsQuiescent());
}

TEST(OceanQueryTests, DynamicAndFoamSettingsAccumulateFixedSubsteps)
{
    OceanDynWaves dynamic;
    dynamic.ConfigureSimulation(20.0f, 3u, 0.1f, 0.6f, 9.81f,
                                0.75f, 0.4f, 2.0f, 1u, 3u);
    OceanWaveImpulseGPU impulse{};
    impulse.CenterRadiusAmp[2] = 1.0f;
    impulse.CenterRadiusAmp[3] = 0.5f;
    dynamic.SetFrameInputs(&impulse, 1u, 4.0f, 0.2f, 0.01f);
    EXPECT_EQ(dynamic.GetPendingSubstepCount(), 0u);
    dynamic.SetFrameInputs(nullptr, 0u, 4.0f, 0.2f, 0.04f);
    EXPECT_EQ(dynamic.GetPendingSubstepCount(), 1u);
    dynamic.FinishSubsteps();
    dynamic.SetFrameInputs(nullptr, 0u, 4.0f, 0.2f, 0.5f);
    EXPECT_EQ(dynamic.GetPendingSubstepCount(), 3u);

    OceanFoamSim foam;
    foam.ConfigureSimulation(10.0f, 2u);
    foam.SetFrameInputs({}, {}, 0u, 0.8f, 0.55f, 1.0f, 0.05f,
                        1.0f, 15.0f, 10.0f, 1.0f, 10.0f, 0.0f, 0.0f);
    EXPECT_EQ(foam.GetPendingSubstepCount(), 0u);
    foam.SetFrameInputs({}, {}, 0u, 0.8f, 0.55f, 1.0f, 0.05f,
                        1.0f, 15.0f, 10.0f, 1.0f, 10.0f, 0.0f, 0.0f);
    EXPECT_EQ(foam.GetPendingSubstepCount(), 1u);
    foam.FinishSubsteps();
    foam.SetFrameInputs({}, {}, 0u, 0.8f, 0.55f, 1.0f, 0.35f,
                        1.0f, 15.0f, 10.0f, 1.0f, 10.0f, 0.0f, 0.0f);
    EXPECT_EQ(foam.GetPendingSubstepCount(), 2u);
}

// Frames whose foam step never ran (no water in view) are caught up by the next
// step as one step over the whole gap: it decays the old foam over the gap, and
// its deposits are scaled so each equals the exponential integral over the gap.
// A normal step is unchanged.
TEST(OceanQueryTests, FoamCatchesUpSkippedFramesInOneClosedFormStep)
{
    constexpr float kFadeRate = 0.8f;
    constexpr float kFrame = 0.1f;
    OceanFoamSim foam;
    const auto frameInputs = [&foam]
    {
        foam.SetFrameInputs({}, {}, 0u, kFadeRate, 0.55f, 1.0f, kFrame, 1.0f, 15.0f, 10.0f, 1.0f,
                            10.0f, 0.0f, 0.0f);
    };
    foam.SetShorelineInputs({}, {}, 0.65f, 2.0f, false);
    frameInputs();
    frameInputs();
    frameInputs();

    OceanFoamParamsGPU params{};
    foam.FillParams(params, 0u, 0u);
    const float gap = 3.0f * kFrame;
    EXPECT_FLOAT_EQ(params.DeltaTime, gap);
    const auto integralScale = [gap](float rate) { return (1.0f - std::exp(-rate * gap)) / (rate * gap); };
    EXPECT_NEAR(params.Strength, integralScale(kFadeRate), 1e-6f);
    EXPECT_NEAR(params.ShorelineStrength, 2.0f * integralScale(params.ShorelineFadeRateScale * kFadeRate), 1e-6f);
    foam.FinishSubsteps();

    frameInputs();
    foam.FillParams(params, 0u, 0u);
    EXPECT_FLOAT_EQ(params.DeltaTime, kFrame);
    EXPECT_FLOAT_EQ(params.Strength, 1.0f);
    EXPECT_FLOAT_EQ(params.ShorelineStrength, 2.0f);
}

// The declare runs once per presented window: one window dispatching the waves
// keeps their CPU copy current while a second window, with no water in view,
// declares between its frames. The copy goes stale only once no window has
// dispatched for the hold.
TEST(OceanQueryTests, WaveDataStaysCurrentWhileAnyWindowDispatches)
{
    using Clock = OceanSimulationDemand::Clock;
    OceanSimulationDemand demand;
    Clock::time_point now{};
    const auto halfFrame = std::chrono::microseconds(8333);
    for (int frame = 0; frame < 240; ++frame)
    {
        // Window A: the bookkeeping runs before its views claim the waves.
        now += halfFrame;
        demand.Update(now);
        if (frame > 0)
        {
            EXPECT_FALSE(demand.IsWaveDataStale(now)) << "window A, frame " << frame;
        }
        demand.NoteWaveDispatch(now);
        // Window B: no water in view, no dispatch.
        now += halfFrame;
        demand.Update(now);
        EXPECT_FALSE(demand.IsWaveDataStale(now)) << "window B, frame " << frame;
    }
    const Clock::time_point lastDispatch = now - halfFrame;
    EXPECT_FALSE(demand.IsWaveDataStale(lastDispatch + OceanSimulationDemand::kHold - std::chrono::milliseconds(1)));
    EXPECT_TRUE(demand.IsWaveDataStale(lastDispatch + OceanSimulationDemand::kHold));
}

// A gameplay query holds the wave simulation for a span of time, whatever the
// frame rate: a once-per-0.4 s query at 1000 frames per second never lapses.
TEST(OceanQueryTests, SurfaceQueryHoldIsTimeBased)
{
    using Clock = OceanSimulationDemand::Clock;
    OceanSimulationDemand demand;
    Clock::time_point now{};
    EXPECT_FALSE(demand.HasRecentSurfaceQueries(now));
    for (int frame = 0; frame < 2000; ++frame)
    {
        if (frame % 400 == 0)
            demand.NoteSurfaceQuery();
        now += std::chrono::milliseconds(1);
        demand.Update(now);
        EXPECT_TRUE(demand.HasRecentSurfaceQueries(now)) << "frame " << frame;
    }
    now += OceanSimulationDemand::kHold;
    EXPECT_FALSE(demand.HasRecentSurfaceQueries(now));
}

TEST(OceanQueryTests, FlowSimSamplesRectangularCurrent)
{
    OceanFlowSim flow;
    OceanFlowSourceGPU source{};
    source.OriginExtent[0] = 0.0f;
    source.OriginExtent[1] = 0.0f;
    source.OriginExtent[2] = 10.0f;
    source.OriginExtent[3] = 10.0f;
    source.FlowVelocity[0] = 2.0f;
    source.FlowVelocity[1] = -1.0f;
    flow.SetSources(&source, 1u);

    const OceanCurrentSample center = flow.SampleFlow(0.0f, 0.0f);
    EXPECT_TRUE(center.Valid);
    EXPECT_NEAR(center.FlowX, 2.0f, 1e-5f);
    EXPECT_NEAR(center.FlowZ, -1.0f, 1e-5f);
    EXPECT_EQ(center.RectSourceCount, 1u);

    const OceanCurrentSample edge = flow.SampleFlow(9.5f, 0.0f);
    EXPECT_GT(edge.FlowX, 0.0f);
    EXPECT_LT(edge.FlowX, center.FlowX);

    const OceanCurrentSample outside = flow.SampleFlow(11.0f, 0.0f);
    EXPECT_TRUE(outside.Valid);
    EXPECT_FLOAT_EQ(outside.FlowX, 0.0f);
    EXPECT_FLOAT_EQ(outside.FlowZ, 0.0f);
}

TEST(OceanQueryTests, FlowSimSamplesPolygonCurrent)
{
    OceanFlowSim flow;
    OceanFlowPolygonGPU poly{};
    poly.Meta[0] = 4.0f;
    poly.Bounds[0] = -2.0f;
    poly.Bounds[1] = -2.0f;
    poly.Bounds[2] = 2.0f;
    poly.Bounds[3] = 2.0f;
    poly.FlowVelocity[0] = -0.5f;
    poly.FlowVelocity[1] = 3.0f;
    poly.Points[0][0] = -2.0f;
    poly.Points[0][1] = -2.0f;
    poly.Points[1][0] = 2.0f;
    poly.Points[1][1] = -2.0f;
    poly.Points[2][0] = 2.0f;
    poly.Points[2][1] = 2.0f;
    poly.Points[3][0] = -2.0f;
    poly.Points[3][1] = 2.0f;
    flow.SetPolygonSources(&poly, 1u);

    const OceanCurrentSample inside = flow.SampleFlow(0.0f, 0.0f);
    EXPECT_TRUE(inside.Valid);
    EXPECT_NEAR(inside.FlowX, -0.5f, 1e-5f);
    EXPECT_NEAR(inside.FlowZ, 3.0f, 1e-5f);
    EXPECT_EQ(inside.PolygonSourceCount, 1u);

    const OceanCurrentSample outside = flow.SampleFlow(3.0f, 0.0f);
    EXPECT_FLOAT_EQ(outside.FlowX, 0.0f);
    EXPECT_FLOAT_EQ(outside.FlowZ, 0.0f);
}

TEST(OceanQueryTests, FlowSimReportsTextureFlowMapFootprints)
{
    OceanFlowSim flow;
    OceanFlowMapSourceGPU map{};
    map.OriginExtent[0] = 0.0f;
    map.OriginExtent[1] = 0.0f;
    map.OriginExtent[2] = 5.0f;
    map.OriginExtent[3] = 5.0f;
    map.StrengthFeather[0] = 4.0f;
    map.StrengthFeather[2] = 0.25f;
    map.StrengthFeather[3] = -0.75f;
    ::GameEngine::Rendering::TextureHandle texture{};
    OceanCpuTextureRG cpuTexture{};
    cpuTexture.Width = 1u;
    cpuTexture.Height = 1u;
    cpuTexture.RG = {0.75f, 0.25f};
    const auto sharedCpuTexture = std::make_shared<const OceanCpuTextureRG>(cpuTexture);
    flow.SetFlowMapSources(&map, &texture, 1u, &sharedCpuTexture);

    const OceanCurrentSample inside = flow.SampleFlow(0.0f, 0.0f);
    EXPECT_TRUE(inside.Valid);
    EXPECT_TRUE(inside.TextureFlowMapContributes);
    EXPECT_EQ(inside.TextureFlowMapCount, 1u);
    EXPECT_NEAR(inside.FlowX, 2.25f, 1e-5f);
    EXPECT_NEAR(inside.FlowZ, -2.75f, 1e-5f);

    const OceanCurrentSample outside = flow.SampleFlow(6.0f, 0.0f);
    EXPECT_FALSE(outside.TextureFlowMapContributes);
    EXPECT_FLOAT_EQ(outside.FlowX, 0.0f);
    EXPECT_FLOAT_EQ(outside.FlowZ, 0.0f);
}

TEST(OceanQueryTests, WaterBodyPolygonConstrainsSurfaceQueries)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanRenderFeature::WaterBodyPolygon polygon{};
    polygon.PointCount = 3u;
    polygon.PointsXZ[0].x = 0.0f;
    polygon.PointsXZ[0].y = 0.0f;
    polygon.PointsXZ[1].x = 10.0f;
    polygon.PointsXZ[1].y = 0.0f;
    polygon.PointsXZ[2].x = 0.0f;
    polygon.PointsXZ[2].y = 10.0f;

    feature.SetWaterBodies({}, true);
    feature.SetWaterBodyPolygons({polygon});

    EXPECT_TRUE(feature.IsSurfaceQueryAllowed(1.0f, 1.0f));
    EXPECT_FALSE(feature.IsSurfaceQueryAllowed(8.0f, 8.0f));
    EXPECT_TRUE(feature.SampleSurface({1.0, 0.0, 1.0}).Valid);
    EXPECT_FALSE(feature.SampleSurface({8.0, 0.0, 8.0}).Valid);
}

TEST(OceanQueryTests, PolygonFootprintsClassifyPointsBesideANearlyHorizontalEdgeExactly)
{
    // The bottom edge rises 5e-7 over 10 units, so at x = 6 it sits at z = 3e-7: the point
    // (6, 2.5e-7) is just below it and outside, while (4, 2.5e-7) is just above it and inside.
    const std::array<Mathematics::Vector2, 4> corners = {{{0.0f, 0.0f}, {10.0f, 5e-7f}, {10.0f, 1.0f}, {0.0f, 1.0f}}};

    OceanRenderFeature feature;
    OceanRenderFeature::WaterBodyPolygon body{};
    OceanRenderFeature::UnderwaterVolumePolygon volume{};
    volume.SurfaceY = 2.0f;
    volume.Depth = 5.0f;
    OceanRenderFeature::WaterBodyWavePolygon wave{};
    wave.Weight = 0.25f;
    OceanFlowPolygonGPU flowPolygon{};
    flowPolygon.Meta[0] = 4.0f;
    flowPolygon.Bounds[2] = 10.0f;
    flowPolygon.Bounds[3] = 1.0f;
    flowPolygon.FlowVelocity[0] = 1.0f;
    body.PointCount = volume.PointCount = wave.PointCount = 4u;
    for (uint32 i = 0; i < 4u; ++i)
    {
        body.PointsXZ[i].x = volume.PointsXZ[i].x = wave.X[i] = flowPolygon.Points[i][0] = corners[i].x;
        body.PointsXZ[i].y = volume.PointsXZ[i].y = wave.Z[i] = flowPolygon.Points[i][1] = corners[i].y;
    }
    feature.SetWaterBodies({}, true);
    feature.SetWaterBodyPolygons({body});
    feature.SetUnderwaterVolumePolygons({volume});
    feature.SetWaterBodyWaveOverrides({}, {wave});
    OceanFlowSim flow;
    flow.SetPolygonSources(&flowPolygon, 1u);

    float32 depth = 0.0f;
    EXPECT_TRUE(feature.IsSurfaceQueryAllowed(4.0f, 2.5e-7f));
    EXPECT_FALSE(feature.IsSurfaceQueryAllowed(6.0f, 2.5e-7f));
    EXPECT_TRUE(feature.TestUnderwaterVolume(4.0f, 0.0f, 2.5e-7f, depth));
    EXPECT_FALSE(feature.TestUnderwaterVolume(6.0f, 0.0f, 2.5e-7f, depth));
    EXPECT_NEAR(feature.SampleWaterBodyWaveOverride(Mathematics::WorldPosition{4.0, 0.0, 2.5e-7f}, 0.0f).Weight,
                0.25f, 1e-5f);
    EXPECT_NEAR(feature.SampleWaterBodyWaveOverride(Mathematics::WorldPosition{6.0, 0.0, 2.5e-7f}, 0.0f).Weight,
                1.0f, 1e-5f);
    EXPECT_EQ(flow.SampleFlow(4.0f, 2.5e-7f).PolygonSourceCount, 1u);
    EXPECT_EQ(flow.SampleFlow(6.0f, 2.5e-7f).PolygonSourceCount, 0u);
}

TEST(OceanQueryTests, UnderwaterPolygonVolumeMatchesFootprint)
{
    OceanRenderFeature feature;

    OceanRenderFeature::UnderwaterVolumePolygon polygon{};
    polygon.SurfaceY = 2.0f;
    polygon.Depth = 5.0f;
    polygon.PointCount = 3u;
    polygon.PointsXZ[0].x = 0.0f;
    polygon.PointsXZ[0].y = 0.0f;
    polygon.PointsXZ[1].x = 10.0f;
    polygon.PointsXZ[1].y = 0.0f;
    polygon.PointsXZ[2].x = 0.0f;
    polygon.PointsXZ[2].y = 10.0f;

    feature.SetUnderwaterVolumePolygons({polygon});

    float32 depth = 0.0f;
    EXPECT_TRUE(feature.HasUnderwaterVolumes());
    EXPECT_TRUE(feature.TestUnderwaterVolume(1.0f, 0.0f, 1.0f, depth));
    EXPECT_NEAR(depth, 2.0f, 1e-5f);
    EXPECT_FALSE(feature.TestUnderwaterVolume(8.0f, 0.0f, 8.0f, depth));
    EXPECT_FALSE(feature.TestUnderwaterVolume(1.0f, 3.0f, 1.0f, depth));
    EXPECT_FALSE(feature.TestUnderwaterVolume(1.0f, -4.0f, 1.0f, depth));
}

// The surface culls back faces for a view whose camera is at least the clearance
// above the displaced surface under it. A submerged or near-surface camera and a view
// with no sample this frame draw two-sided. With the authored look off, every view culls.
TEST(OceanQueryTests, SurfaceCullsBackFacesOnlyForAViewAboveTheSurface)
{
    OceanRenderFeature feature;
    OceanParamsGPU params{};
    params.Underwater = 1u;
    feature.SetParams(params);

    constexpr ::GameEngine::Rendering::ViewId kAbove = 1;
    constexpr ::GameEngine::Rendering::ViewId kNear = 2;
    constexpr ::GameEngine::Rendering::ViewId kSubmerged = 3;
    constexpr ::GameEngine::Rendering::ViewId kUnstamped = 4;
    constexpr ::GameEngine::Rendering::ViewId kAtClearance = 5;
    constexpr float kClearance = OceanRenderFeature::kSurfaceCullClearance;
    feature.SetUnderwaterActive(kAbove, false, -kClearance - 7.0f);
    feature.SetUnderwaterActive(kNear, false, -0.9f * kClearance);
    feature.SetUnderwaterActive(kAtClearance, false, -kClearance);
    feature.SetUnderwaterActive(kSubmerged, true, 1.0f);

    EXPECT_FALSE(feature.IsSurfaceUndersideVisible(kAbove));
    EXPECT_TRUE(feature.IsSurfaceUndersideVisible(kNear));
    EXPECT_FALSE(feature.IsSurfaceUndersideVisible(kAtClearance));
    EXPECT_TRUE(feature.IsSurfaceUndersideVisible(kSubmerged));
    EXPECT_TRUE(feature.IsSurfaceUndersideVisible(kUnstamped));

    feature.SetParams(params);
    EXPECT_TRUE(feature.IsSurfaceUndersideVisible(kAbove)) << "a new frame clears the stamps";

    params.Underwater = 0u;
    feature.SetParams(params);
    feature.SetUnderwaterActive(kSubmerged, true, 1.0f);
    EXPECT_FALSE(feature.IsSurfaceUndersideVisible(kSubmerged)) << "the authored look is off";
    EXPECT_FALSE(feature.IsSurfaceUndersideVisible(kUnstamped)) << "the authored look is off";
}

namespace
{
// A camera with its eye at the world origin: its view's ocean frame is the frame of sector (0,0).
::GameEngine::Rendering::CameraData CameraWithItsEyeAtTheOrigin()
{
    ::GameEngine::Rendering::CameraData camera{};
    Engine::Renderer::SetCameraEye(camera, Mathematics::WorldPosition{});
    return camera;
}
} // namespace

TEST(OceanQueryTests, UnderwaterPortalDataKeepsPolygonVolumesExact)
{
    OceanRenderFeature feature;
    OceanParamsGPU params{};
    params.Underwater = 1u;
    feature.SetParams(params);

    OceanRenderFeature::UnderwaterVolumePolygon polygon{};
    polygon.SurfaceY = 4.0f;
    polygon.Depth = 6.0f;
    polygon.PointCount = 3u;
    polygon.PointsXZ[0].x = 0.0f;
    polygon.PointsXZ[0].y = 0.0f;
    polygon.PointsXZ[1].x = 8.0f;
    polygon.PointsXZ[1].y = 0.0f;
    polygon.PointsXZ[2].x = 0.0f;
    polygon.PointsXZ[2].y = 8.0f;

    feature.SetUnderwaterVolumePolygons({polygon});

    OceanUnderwaterPortalData data;
    feature.FillUnderwaterPortalData(data, CameraWithItsEyeAtTheOrigin(), kMaxOceanUnderwaterPortalVolumes,
                                     kMaxOceanUnderwaterPortalExclusions, kMaxOceanUnderwaterPortalPolygons);

    EXPECT_TRUE(data.Enabled);
    EXPECT_TRUE(data.Volumes.empty());
    ASSERT_EQ(data.Polygons.size(), 1u);
    EXPECT_FLOAT_EQ(data.Polygons[0].SurfaceY, 4.0f);
    EXPECT_FLOAT_EQ(data.Polygons[0].Depth, 6.0f);
    EXPECT_EQ(data.Polygons[0].PointCount, 3u);
    EXPECT_FLOAT_EQ(data.Polygons[0].X[1], 8.0f);
    EXPECT_FLOAT_EQ(data.Polygons[0].Z[2], 8.0f);
}

TEST(OceanQueryTests, UnderwaterPortalDataCarriesOccludersWithoutExcludingCamera)
{
    OceanRenderFeature feature;
    OceanParamsGPU params{};
    params.Underwater = 1u;
    feature.SetParams(params);

    OceanRenderFeature::UnderwaterVolumeBox volume{};
    volume.Center.x = 0.0f;
    volume.Center.y = 0.0f;
    volume.Center.z = 0.0f;
    volume.HalfExtent.x = 10.0f;
    volume.HalfExtent.y = 10.0f;
    volume.HalfExtent.z = 10.0f;

    OceanRenderFeature::UnderwaterVolumeBox occluder{};
    occluder.Center.x = 0.0f;
    occluder.Center.y = 0.0f;
    occluder.Center.z = -4.0f;
    occluder.HalfExtent.x = 4.0f;
    occluder.HalfExtent.y = 4.0f;
    occluder.HalfExtent.z = 0.25f;

    feature.SetUnderwaterVolumes({volume});
    feature.SetUnderwaterPortalOccluders({occluder});

    float32 depth = 0.0f;
    EXPECT_FALSE(feature.IsUnderwaterExcluded(0.0f, 0.0f, -4.0f));
    EXPECT_TRUE(feature.TestUnderwaterVolume(0.0f, 0.0f, 0.0f, depth));

    OceanUnderwaterPortalData data;
    feature.FillUnderwaterPortalData(data, CameraWithItsEyeAtTheOrigin(), kMaxOceanUnderwaterPortalVolumes,
                                     kMaxOceanUnderwaterPortalExclusions, kMaxOceanUnderwaterPortalPolygons,
                                     kMaxOceanUnderwaterPortalOccluders);

    EXPECT_TRUE(data.Enabled);
    ASSERT_EQ(data.Occluders.size(), 1u);
    EXPECT_FLOAT_EQ(data.Occluders[0].CenterZ, -4.0f);
    EXPECT_FLOAT_EQ(data.Occluders[0].HalfZ, 0.25f);
}

// A camera at the origin looking along +Z (left-handed, reverse-Z), 60 degrees
// vertical, 16:9.
Mathematics::Matrix4x4 ForwardViewProj()
{
    const Mathematics::Matrix4x4 view = Mathematics::Matrix4x4::LookAt(
        Mathematics::Vector3(0.0f, 0.0f, 0.0f), Mathematics::Vector3(0.0f, 0.0f, 1.0f),
        Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    const Mathematics::Matrix4x4 projection =
        Mathematics::Matrix4x4::PerspectiveReverseZ(Mathematics::ToRadians(60.0f), 16.0f / 9.0f, 0.5f, 600.0f);
    return projection * view;
}

OceanUnderwaterPortalBox PortalBoxAt(float x, float y, float z)
{
    OceanUnderwaterPortalBox box{};
    box.CenterX = x;
    box.CenterY = y;
    box.CenterZ = z;
    box.HalfX = 5.0f;
    box.HalfY = 5.0f;
    box.HalfZ = 5.0f;
    return box;
}

// A dry camera declares the underwater composite only when a portal volume can
// be on screen: a volume in front is, one behind the camera or beside the view
// cone is not, and one straddling a frustum plane with its centre outside is.
TEST(OceanQueryTests, UnderwaterPortalInViewFollowsTheVolumeBounds)
{
    const Mathematics::Matrix4x4 viewProj = ForwardViewProj();
    OceanUnderwaterPortalData data;
    EXPECT_FALSE(IsUnderwaterPortalInView(data, viewProj));

    data.Volumes = {PortalBoxAt(0.0f, 0.0f, 50.0f)};
    EXPECT_TRUE(IsUnderwaterPortalInView(data, viewProj));

    data.Volumes = {PortalBoxAt(0.0f, 0.0f, -50.0f), PortalBoxAt(200.0f, 0.0f, 20.0f)};
    EXPECT_FALSE(IsUnderwaterPortalInView(data, viewProj));

    // The right plane crosses x = 51.3 at z = 50 (horizontal half-angle 45.7
    // degrees): the centre at x = 55 is outside, the face at x = 50 inside.
    data.Volumes = {PortalBoxAt(55.0f, 0.0f, 50.0f)};
    EXPECT_TRUE(IsUnderwaterPortalInView(data, viewProj));
    data.Volumes.clear();

    OceanUnderwaterPortalPolygon polygon{};
    polygon.SurfaceY = 0.0f;
    polygon.Depth = 4.0f;
    polygon.PointCount = 3u;
    polygon.X[0] = -5.0f;
    polygon.Z[0] = 40.0f;
    polygon.X[1] = 5.0f;
    polygon.Z[1] = 40.0f;
    polygon.X[2] = 0.0f;
    polygon.Z[2] = 50.0f;
    data.Polygons = {polygon};
    EXPECT_TRUE(IsUnderwaterPortalInView(data, viewProj));

    for (uint32_t i = 0u; i < polygon.PointCount; ++i)
        polygon.Z[i] -= 90.0f;
    data.Polygons = {polygon};
    EXPECT_FALSE(IsUnderwaterPortalInView(data, viewProj));
    data.Polygons.clear();

    // Spline ribbons: the tree's root branch record carries their bounds.
    OceanRibbonTriangleGPU root{};
    root.Meta[0] = 0x80000000u;
    root.A[0] = -5.0f;
    root.A[1] = -10.0f;
    root.A[2] = -60.0f;
    root.B[0] = 5.0f;
    root.B[1] = 0.0f;
    root.B[2] = -40.0f;
    data.Ribbons = {root};
    EXPECT_FALSE(IsUnderwaterPortalInView(data, viewProj));
    root.A[2] = 40.0f;
    root.B[2] = 60.0f;
    data.Ribbons = {root};
    EXPECT_TRUE(IsUnderwaterPortalInView(data, viewProj));
}

// Reflected caustics are declared only when the band around a water body can be
// on screen: a footprint in front is, one behind the camera is not unless the
// margin reaches into the view, and an unconfined ocean always is.
TEST(OceanQueryTests, WaterFootprintInViewFollowsTheWaterBodies)
{
    const Mathematics::Matrix4x4 viewProj = ForwardViewProj();
    OceanRenderFeature feature;

    OceanRenderFeature::WaterBodyBox ahead{};
    ahead.CenterXZ.y = 50.0f;
    ahead.HalfExtentXZ.x = 5.0f;
    ahead.HalfExtentXZ.y = 5.0f;
    feature.SetWaterBodies({ahead}, true);
    EXPECT_TRUE(feature.IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 0.0f));

    OceanRenderFeature::WaterBodyBox behind = ahead;
    behind.CenterXZ.y = -50.0f;
    feature.SetWaterBodies({behind}, true);
    EXPECT_FALSE(feature.IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 0.0f));
    EXPECT_TRUE(feature.IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 60.0f));

    // A body whose footprint lies in view but whose band is far below it.
    feature.SetWaterBodies({ahead}, true);
    EXPECT_FALSE(feature.IsWaterFootprintInView(viewProj, -200.0f, -150.0f, 0.0f));

    OceanRenderFeature::WaterBodyPolygon polygon{};
    polygon.PointCount = 3u;
    polygon.PointsXZ[0].x = -5.0f;
    polygon.PointsXZ[0].y = -40.0f;
    polygon.PointsXZ[1].x = 5.0f;
    polygon.PointsXZ[1].y = -40.0f;
    polygon.PointsXZ[2].x = 0.0f;
    polygon.PointsXZ[2].y = -50.0f;
    feature.SetWaterBodies({}, true);
    feature.SetWaterBodyPolygons({polygon});
    EXPECT_FALSE(feature.IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 0.0f));
    EXPECT_TRUE(feature.IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 60.0f));
    for (uint32_t i = 0u; i < polygon.PointCount; ++i)
        polygon.PointsXZ[i].y += 90.0f;
    feature.SetWaterBodyPolygons({polygon});
    EXPECT_TRUE(feature.IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 0.0f));

    feature.SetWaterBodyPolygons({});

    OceanRenderFeature::WaterBodyStamp stamp{};
    stamp.CenterZ = -50.0f;
    stamp.HalfWidth = 5.0f;
    feature.SetWaterBodyStamps({stamp});
    EXPECT_FALSE(feature.IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 0.0f));
    stamp.CenterZ = 50.0f;
    feature.SetWaterBodyStamps({stamp});
    EXPECT_TRUE(feature.IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 0.0f));
    feature.SetWaterBodyStamps({});

    // A surface-carrying spline ribbon counts by its XZ bounds (A/B/C: x, z).
    OceanRibbonTriangleGPU ribbon{};
    ribbon.Meta[0] = 16u;
    ribbon.A[0] = -5.0f;
    ribbon.A[1] = -45.0f;
    ribbon.B[0] = 5.0f;
    ribbon.B[1] = -45.0f;
    ribbon.C[0] = 0.0f;
    ribbon.C[1] = -55.0f;
    feature.GetSplineRaster().SetTriangles({ribbon});
    EXPECT_FALSE(feature.IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 0.0f));
    ribbon.A[1] = ribbon.B[1] = 45.0f;
    ribbon.C[1] = 55.0f;
    feature.GetSplineRaster().SetTriangles({ribbon});
    EXPECT_TRUE(feature.IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 0.0f));
    feature.GetSplineRaster().SetTriangles({});

    feature.SetWaterBodies({behind}, false);
    EXPECT_TRUE(feature.IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 0.0f));
    // An unbounded ocean is a band across the whole world: a band above the
    // frustum's reach is out of view.
    EXPECT_FALSE(feature.IsWaterFootprintInView(viewProj, 400.0f, 500.0f, 0.0f));
}

// The reflected-caustics band is measured from sea level, widened by how far the
// shader's surface can move: twice the measured FFT maximum (floored, capped at
// the clamp), the clamp when nothing was measured, or the summed Gerstner
// amplitudes.
TEST(OceanQueryTests, ReflectedCausticsDisplacementBoundCoversTheSurface)
{
    OceanParamsGPU params{};
    params.WaveMode = 1u;
    params.FFTCascadeCount = 3u;
    params.MaxVerticalDisplacement = 10.0f;
    EXPECT_FLOAT_EQ(ReflectedCausticsSurfaceDisplacementBound(params, nullptr), 10.0f);
    const float calm = 0.4f;
    EXPECT_FLOAT_EQ(ReflectedCausticsSurfaceDisplacementBound(params, &calm), 0.8f);
    const float glassy = 0.01f;
    EXPECT_FLOAT_EQ(ReflectedCausticsSurfaceDisplacementBound(params, &glassy),
                    kReflectedCausticsMeasuredBoundFloor);
    const float rough = 7.0f;
    EXPECT_FLOAT_EQ(ReflectedCausticsSurfaceDisplacementBound(params, &rough), 10.0f);

    params.FFTCascadeCount = 0u;
    params.GerstnerWaveCount = 2u;
    params.Waves[0].Amplitude = 0.75f;
    params.Waves[1].Amplitude = -0.5f;
    EXPECT_FLOAT_EQ(ReflectedCausticsSurfaceDisplacementBound(params, &calm), 1.25f);
}

// Reflected caustics are off until a scene raises the strength: a zero strength
// declares no pass, on the component and on the feature's settings before the
// first extraction.
TEST(OceanQueryTests, ReflectedCausticsAreOffByDefault)
{
    EXPECT_EQ(Components::OceanSurface{}.ReflectedCausticsStrength, 0.0f);
    EXPECT_EQ(OceanUnderwaterSettings{}.ReflectedCaustics_Strength, 0.0f);
}

// The measured bound holds the largest sample of at least the last second, and
// forgets samples once two seconds have passed without one.
TEST(OceanQueryTests, RecentMaximumCoversAtLeastTheLastWindow)
{
    using namespace std::chrono_literals;
    const OceanRecentMaximum::Clock::time_point t0{};
    OceanRecentMaximum recent;
    float value = 0.0f;
    EXPECT_FALSE(recent.Get(t0, value));

    recent.Add(3.0f, t0);
    recent.Add(1.0f, t0 + 500ms);
    ASSERT_TRUE(recent.Get(t0 + 900ms, value));
    EXPECT_FLOAT_EQ(value, 3.0f);

    recent.Add(1.0f, t0 + 1200ms);
    ASSERT_TRUE(recent.Get(t0 + 1900ms, value));
    EXPECT_FLOAT_EQ(value, 3.0f);

    recent.Add(0.5f, t0 + 2500ms);
    ASSERT_TRUE(recent.Get(t0 + 2600ms, value));
    EXPECT_FLOAT_EQ(value, 1.0f);

    EXPECT_FALSE(recent.Get(t0 + 6000ms, value));
}

TEST(OceanQueryTests, UnderwaterExclusionOverridesVolume)
{
    OceanRenderFeature feature;

    OceanRenderFeature::UnderwaterVolumeBox volume{};
    volume.Center.x = 0.0f;
    volume.Center.y = 0.0f;
    volume.Center.z = 0.0f;
    volume.HalfExtent.x = 10.0f;
    volume.HalfExtent.y = 10.0f;
    volume.HalfExtent.z = 10.0f;

    OceanRenderFeature::UnderwaterVolumeBox exclusion{};
    exclusion.Center.x = 0.0f;
    exclusion.Center.y = 0.0f;
    exclusion.Center.z = 0.0f;
    exclusion.HalfExtent.x = 2.0f;
    exclusion.HalfExtent.y = 2.0f;
    exclusion.HalfExtent.z = 2.0f;

    feature.SetUnderwaterVolumes({volume});
    feature.SetUnderwaterExclusionVolumes({exclusion});

    float32 depth = 0.0f;
    EXPECT_TRUE(feature.IsUnderwaterExcluded(0.0f, 0.0f, 0.0f));
    EXPECT_FALSE(feature.TestUnderwaterVolume(0.0f, 0.0f, 0.0f, depth));
    EXPECT_TRUE(feature.TestUnderwaterVolume(5.0f, 0.0f, 0.0f, depth));
    EXPECT_NEAR(depth, 10.0f, 1e-5f);
}

TEST(OceanQueryTests, WaterBodyWaveOverrideScalesQueryHeight)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanParamsGPU params{};
    params.SeaLevel = 2.0f;
    params.GerstnerWaveCount = 1u;
    params.Waves[0].DirectionX = 1.0f;
    params.Waves[0].Amplitude = 4.0f;
    params.Waves[0].Wavelength = 4.0f;
    params.Waves[0].Speed = 1.0f;
    feature.SetParams(params);

    OceanRenderFeature::WaterBodyWaveBox box{};
    box.CenterX = 1.0f;
    box.CenterZ = 0.0f;
    box.HalfX = 2.0f;
    box.HalfZ = 2.0f;
    box.Weight = 0.25f;
    box.Chop = 0.5f;
    feature.SetWaterBodyWaveOverrides({box}, {});

    const OceanSurfaceSample inside = feature.SampleSurface({1.0, 0.0, 0.0});
    const OceanSurfaceSample outside = feature.SampleSurface({5.0, 0.0, 0.0});

    EXPECT_TRUE(inside.Valid);
    EXPECT_NEAR(inside.Height, 3.0f, 1e-4f);
    EXPECT_NEAR(inside.DisplacementWS[0], 0.0f, 1e-4f);
    EXPECT_NEAR(inside.WaveWeight, 0.25f, 1e-5f);
    EXPECT_NEAR(inside.WaveChop, 0.5f, 1e-5f);
    EXPECT_NEAR(inside.LocalWaveHeight, 0.0f, 1e-5f);
    EXPECT_TRUE(outside.Valid);
    EXPECT_NEAR(outside.Height, 6.0f, 1e-4f);
    EXPECT_NEAR(outside.WaveWeight, 1.0f, 1e-5f);
    EXPECT_NEAR(outside.WaveChop, 1.0f, 1e-5f);
    EXPECT_NEAR(outside.LocalWaveHeight, 0.0f, 1e-5f);
}

TEST(OceanQueryTests, TextureWaveMaskFootprintIsReportedBySurfaceQueries)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanParamsGPU params{};
    params.SeaLevel = 0.0f;
    feature.SetParams(params);

    OceanRenderFeature::WaterBodyWaveTextureBox box{};
    box.CenterX = 0.0f;
    box.CenterZ = 0.0f;
    box.HalfX = 5.0f;
    box.HalfZ = 4.0f;
    box.WeightScale = 2.0f;
    box.ChopScale = 0.5f;
    box.WeightBias = 0.1f;
    box.ChopBias = 0.2f;
    box.Feather = 1.0f;
    box.Texture = std::make_shared<const OceanCpuTextureRG>(OceanCpuTextureRG{1u, 1u, {0.25f, 0.5f}});
    feature.SetWaterBodyWaveOverrides({}, {}, {box});

    const OceanSurfaceSample inside = feature.SampleSurface({0.0, 0.0, 0.0});
    const OceanSurfaceSample outside = feature.SampleSurface({8.0, 0.0, 0.0});

    EXPECT_TRUE(inside.Valid);
    EXPECT_TRUE(inside.TextureWaveMaskContributes);
    EXPECT_EQ(inside.TextureWaveMaskCount, 1u);
    EXPECT_NEAR(inside.WaveWeight, 0.6f, 1e-5f);
    EXPECT_NEAR(inside.WaveChop, 0.45f, 1e-5f);
    EXPECT_TRUE(outside.Valid);
    EXPECT_FALSE(outside.TextureWaveMaskContributes);
    EXPECT_EQ(outside.TextureWaveMaskCount, 0u);
    EXPECT_NEAR(outside.WaveWeight, 1.0f, 1e-5f);
    EXPECT_NEAR(outside.WaveChop, 1.0f, 1e-5f);

    const Mathematics::WorldPosition points[2] = {{0.0, 0.0, 0.0}, {8.0, 0.0, 0.0}};
    OceanSurfaceSample samples[2]{};
    feature.SampleSurfaces(points, 2u, samples);
    EXPECT_TRUE(samples[0].TextureWaveMaskContributes);
    EXPECT_NEAR(samples[0].WaveWeight, 0.6f, 1e-5f);
    EXPECT_NEAR(samples[0].WaveChop, 0.45f, 1e-5f);
    EXPECT_FALSE(samples[1].TextureWaveMaskContributes);
}

TEST(OceanQueryTests, WaterBodyWaveOverrideScalesQueryHorizontalDisplacement)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanParamsGPU params{};
    params.SeaLevel = 2.0f;
    params.ChoppyScale = 1.0f;
    params.GerstnerWaveCount = 1u;
    params.Waves[0].DirectionX = 1.0f;
    params.Waves[0].DirectionZ = 0.0f;
    params.Waves[0].Amplitude = 3.0f;
    params.Waves[0].Wavelength = 4.0f;
    params.Waves[0].Steepness = 0.5f;
    params.Waves[0].Speed = 1.0f;
    feature.SetParams(params);

    OceanRenderFeature::WaterBodyWaveBox box{};
    box.CenterX = 0.0f;
    box.CenterZ = 0.0f;
    box.HalfX = 2.0f;
    box.HalfZ = 2.0f;
    box.Weight = 0.5f;
    box.Chop = 0.25f;
    feature.SetWaterBodyWaveOverrides({box}, {});

    const OceanSurfaceSample inside = feature.SampleSurface({0.0, 0.0, 0.0});
    const OceanSurfaceSample outside = feature.SampleSurface({5.0, 0.0, 0.0});

    EXPECT_TRUE(inside.Valid);
    EXPECT_NEAR(inside.Height, 2.0f, 1e-4f);
    EXPECT_NEAR(inside.DisplacementWS[0], 0.1875f, 1e-4f);
    EXPECT_NEAR(inside.PositionWS.X, 0.1875, 1e-4);
    EXPECT_NEAR(inside.WaveWeight, 0.5f, 1e-5f);
    EXPECT_NEAR(inside.WaveChop, 0.25f, 1e-5f);
    EXPECT_TRUE(outside.Valid);
    EXPECT_NEAR(outside.WaveWeight, 1.0f, 1e-5f);
    EXPECT_NEAR(outside.WaveChop, 1.0f, 1e-5f);
}

TEST(OceanQueryTests, WaterBodyLocalWaveAddsQueryHeight)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanParamsGPU params{};
    params.SeaLevel = 2.0f;
    params.Time = 0.0f;
    feature.SetParams(params);

    OceanRenderFeature::WaterBodyWaveBox box{};
    box.CenterX = 1.0f;
    box.CenterZ = 0.0f;
    box.HalfX = 2.0f;
    box.HalfZ = 2.0f;
    box.Weight = 1.0f;
    box.LocalAmplitude = 1.5f;
    box.LocalWavelength = 4.0f;
    box.LocalDirX = 1.0f;
    box.LocalDirZ = 0.0f;
    feature.SetWaterBodyWaveOverrides({box}, {});

    const OceanSurfaceSample inside = feature.SampleSurface({1.0, 0.0, 0.0});
    const OceanSurfaceSample outside = feature.SampleSurface({5.0, 0.0, 0.0});

    EXPECT_TRUE(inside.Valid);
    EXPECT_NEAR(inside.Height, 3.5f, 1e-4f);
    EXPECT_NEAR(inside.WaveWeight, 1.0f, 1e-5f);
    EXPECT_NEAR(inside.WaveChop, 1.0f, 1e-5f);
    EXPECT_NEAR(inside.LocalWaveHeight, 1.5f, 1e-4f);
    EXPECT_TRUE(outside.Valid);
    EXPECT_NEAR(outside.Height, 2.0f, 1e-4f);
    EXPECT_NEAR(outside.LocalWaveHeight, 0.0f, 1e-5f);
}

TEST(OceanQueryTests, WaterBodyLocalFFTBlendIsReportedByQueries)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanParamsGPU params{};
    params.SeaLevel = 2.0f;
    feature.SetParams(params);

    OceanRenderFeature::WaterBodyWaveBox box{};
    box.CenterX = 1.0f;
    box.CenterZ = 0.0f;
    box.HalfX = 2.0f;
    box.HalfZ = 2.0f;
    box.Weight = 1.0f;
    box.LocalFFTBlend = 1.0f;
    box.LocalFFTStream = 6u;
    feature.SetWaterBodyWaveOverrides({box}, {});

    const OceanSurfaceSample inside = feature.SampleSurface({1.0, 0.0, 0.0});
    const OceanSurfaceSample outside = feature.SampleSurface({5.0, 0.0, 0.0});

    EXPECT_TRUE(inside.Valid);
    EXPECT_NEAR(inside.LocalFFTBlend, 1.0f, 1e-5f);
    EXPECT_EQ(inside.LocalFFTStream, 6u);
    EXPECT_TRUE(outside.Valid);
    EXPECT_NEAR(outside.LocalFFTBlend, 0.0f, 1e-5f);
    EXPECT_EQ(outside.LocalFFTStream, 0u);
}

TEST(OceanQueryTests, PolygonWaterBodyLocalFFTBlendIsReported)
{
    OceanRenderFeature feature;

    OceanRenderFeature::WaterBodyWavePolygon polygon{};
    polygon.PointCount = 3u;
    polygon.X[0] = 0.0f;
    polygon.Z[0] = 0.0f;
    polygon.X[1] = 8.0f;
    polygon.Z[1] = 0.0f;
    polygon.X[2] = 0.0f;
    polygon.Z[2] = 8.0f;
    polygon.Weight = 1.0f;
    polygon.LocalFFTBlend = 0.75f;
    polygon.LocalFFTStream = 7u;
    feature.SetWaterBodyWaveOverrides({}, {polygon});

    const auto inside = feature.SampleWaterBodyWaveOverride(Mathematics::WorldPosition{1.0, 0.0, 1.0}, 0.0f);
    const auto outside = feature.SampleWaterBodyWaveOverride(Mathematics::WorldPosition{7.0, 0.0, 7.0}, 0.0f);

    EXPECT_NEAR(inside.LocalFFTBlend, 0.75f, 1e-5f);
    EXPECT_EQ(inside.LocalFFTStream, 7u);
    EXPECT_NEAR(outside.LocalFFTBlend, 0.0f, 1e-5f);
    EXPECT_EQ(outside.LocalFFTStream, 0u);
}

TEST(OceanQueryTests, WaterBodyLocalWavePacketAddsQueryHeight)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanParamsGPU params{};
    params.SeaLevel = 2.0f;
    params.Time = 0.0f;
    feature.SetParams(params);

    OceanRenderFeature::WaterBodyWaveBox box{};
    box.CenterX = 1.0f;
    box.CenterZ = 0.0f;
    box.HalfX = 2.0f;
    box.HalfZ = 2.0f;
    box.Weight = 1.0f;
    box.LocalWaveCount = 2u;
    box.LocalAmplitude = 1.0f;
    box.LocalWavelength = 4.0f;
    box.LocalDirX = 1.0f;
    box.LocalDirZ = 0.0f;
    box.LocalWaveExtra[0][0] = 0.5f;
    box.LocalWaveExtra[0][1] = 4.0f;
    box.LocalWaveExtra[0][2] = 1.0f;
    box.LocalWaveExtra[0][3] = 0.0f;
    feature.SetWaterBodyWaveOverrides({box}, {});

    const OceanSurfaceSample inside = feature.SampleSurface({1.0, 0.0, 0.0});
    const OceanSurfaceSample outside = feature.SampleSurface({5.0, 0.0, 0.0});

    EXPECT_TRUE(inside.Valid);
    EXPECT_NEAR(inside.Height, 3.5f, 1e-4f);
    EXPECT_TRUE(outside.Valid);
    EXPECT_NEAR(outside.Height, 2.0f, 1e-4f);
}

TEST(OceanQueryTests, WaterBodyWaveFeatherBlendsQueryHeightAtEdge)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanParamsGPU params{};
    params.SeaLevel = 2.0f;
    params.Time = 0.0f;
    feature.SetParams(params);

    OceanRenderFeature::WaterBodyWaveBox box{};
    box.CenterX = 0.0f;
    box.CenterZ = 0.0f;
    box.HalfX = 10.0f;
    box.HalfZ = 10.0f;
    box.Weight = 1.0f;
    box.Chop = 0.2f;
    box.Feather = 4.0f;
    box.LocalAmplitude = 1.0f;
    box.LocalWavelength = 4.0f;
    box.LocalDirX = 1.0f;
    box.LocalDirZ = 0.0f;
    feature.SetWaterBodyWaveOverrides({box}, {});

    const OceanSurfaceSample edge = feature.SampleSurface({9.0, 0.0, 0.0});
    const OceanSurfaceSample outside = feature.SampleSurface({11.0, 0.0, 0.0});

    EXPECT_TRUE(edge.Valid);
    EXPECT_NEAR(edge.Height, 2.15625f, 1e-4f);
    EXPECT_NEAR(edge.WaveChop, 0.875f, 1e-5f);
    EXPECT_NEAR(edge.LocalWaveHeight, 0.15625f, 1e-5f);
    EXPECT_TRUE(outside.Valid);
    EXPECT_NEAR(outside.Height, 2.0f, 1e-4f);
    EXPECT_NEAR(outside.WaveChop, 1.0f, 1e-5f);
}

TEST(OceanQueryTests, WaterBodyLocalWaveTiltsQueryNormal)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanParamsGPU params{};
    params.SeaLevel = 0.0f;
    params.Time = 0.0f;
    feature.SetParams(params);

    OceanRenderFeature::WaterBodyWaveBox box{};
    box.CenterX = 0.0f;
    box.CenterZ = 0.0f;
    box.HalfX = 2.0f;
    box.HalfZ = 2.0f;
    box.Weight = 1.0f;
    box.LocalAmplitude = 1.0f;
    box.LocalWavelength = 4.0f;
    box.LocalDirX = 1.0f;
    box.LocalDirZ = 0.0f;
    feature.SetWaterBodyWaveOverrides({box}, {});

    const OceanSurfaceSample sample = feature.SampleSurface({0.0, 0.0, 0.0});

    const float32 waveNumber = 2.0f * std::numbers::pi_v<float> / box.LocalWavelength;
    const float32 expectedNy = 1.0f / std::sqrt(waveNumber * waveNumber + 1.0f);
    const float32 expectedNx = -waveNumber * expectedNy;

    EXPECT_TRUE(sample.Valid);
    EXPECT_NEAR(sample.Height, 0.0f, 1e-5f);
    EXPECT_NEAR(sample.LocalWaveHeight, 0.0f, 1e-5f);
    EXPECT_NEAR(sample.LocalWaveSlopeX, waveNumber, 1e-5f);
    EXPECT_NEAR(sample.LocalWaveSlopeZ, 0.0f, 1e-5f);
    EXPECT_NEAR(sample.NormalWS[0], expectedNx, 1e-5f);
    EXPECT_NEAR(sample.NormalWS[1], expectedNy, 1e-5f);
    EXPECT_NEAR(sample.NormalWS[2], 0.0f, 1e-5f);
}

TEST(OceanQueryTests, SurfaceSampleReportsDepthDerivedShorelineFactors)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanParamsGPU params{};
    params.SeaLevel = 0.0f;
    params.SubSurfaceDepthMax = 10.0f;
    params.SubSurfaceDepthPower = 2.0f;
    params.ShorelineFoamMaxDepth = 4.0f;
    params.ShorelineFoamStrength = 2.0f;
    params.FoamAmount = 0.5f;
    feature.SetParams(params);

    OceanSeabedGPU seabed{};
    seabed.OriginExtent[2] = 10.0f;
    seabed.OriginExtent[3] = 10.0f;
    seabed.HeightSlope[0] = -2.0f;
    feature.GetSeabedDepth().SetSeabeds(&seabed, 1u, nullptr, 0u, params.SeaLevel, params.SubSurfaceDepthMax);

    const OceanSurfaceSample sample = feature.SampleSurface({0.0, 0.0, 0.0});

    EXPECT_TRUE(sample.Valid);
    EXPECT_TRUE(sample.HasWaterDepth);
    EXPECT_NEAR(sample.WaterDepth, 2.0f, 1e-5f);
    EXPECT_NEAR(sample.ShallowWaterFactor, 0.64f, 1e-5f);
    EXPECT_NEAR(sample.ShorelineContactFactor, 0.5f, 1e-5f);
    EXPECT_NEAR(sample.ShorelineFoamFactor, 0.5f, 1e-5f);
}

TEST(OceanQueryTests, DeferredSurfaceQueryBatchCompletesWhenProcessed)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanParamsGPU params{};
    params.SeaLevel = 3.0f;
    feature.SetParams(params);

    const Mathematics::WorldPosition points[2] = {{1.0, 0.0, 2.0}, {-4.0, 0.0, 5.0}};
    const OceanSurfaceQueryHandle handle = feature.EnqueueSurfaceQueries(points, 2u);

    EXPECT_NE(handle, OceanSurfaceQueryHandle{0});
    EXPECT_FALSE(feature.IsSurfaceQueryReady(handle));

    feature.ProcessQueuedSurfaceQueries();

    OceanSurfaceSample samples[2]{};
    uint32 count = 0u;
    EXPECT_TRUE(feature.IsSurfaceQueryReady(handle));
    EXPECT_TRUE(feature.CopySurfaceQueryResults(handle, samples, 2u, &count));
    EXPECT_EQ(count, 2u);
    EXPECT_TRUE(samples[0].Valid);
    EXPECT_TRUE(samples[1].Valid);
    EXPECT_FLOAT_EQ(samples[0].Height, 3.0f);
    EXPECT_FLOAT_EQ(samples[1].Height, 3.0f);
    EXPECT_FALSE(feature.IsSurfaceQueryReady(handle));
}

TEST(OceanQueryTests, SeabedDepthSamplesAnalyticPlane)
{
    OceanSeabedDepth depthCache;
    OceanSeabedGPU seabed{};
    seabed.OriginExtent[0] = 0.0f;
    seabed.OriginExtent[1] = 0.0f;
    seabed.OriginExtent[2] = 10.0f;
    seabed.OriginExtent[3] = 20.0f;
    seabed.HeightSlope[0] = -4.0f;
    seabed.HeightSlope[1] = -0.25f;
    seabed.HeightSlope[2] = 0.5f;

    depthCache.SetSeabeds(&seabed, 1, nullptr, 0, 2.0f, kDepthBandSaturationMeters);

    float32 depth = 0.0f;
    EXPECT_TRUE(depthCache.SampleDepth(4.0f, 2.0f, depth));
    EXPECT_NEAR(depth, 6.0f, 1e-5f);
    EXPECT_FALSE(depthCache.SampleDepth(11.0f, 0.0f, depth));
}

TEST(OceanQueryTests, DynamicDepthContributorOverridesToShallowerDepth)
{
    OceanSeabedDepth depthCache;

    OceanSeabedGPU seabed{};
    seabed.OriginExtent[2] = 10.0f;
    seabed.OriginExtent[3] = 10.0f;
    seabed.HeightSlope[0] = -8.0f;

    OceanDepthContributorGPU contributor{};
    contributor.OriginExtent[2] = 2.0f;
    contributor.OriginExtent[3] = 2.0f;
    contributor.DepthShape[0] = 1.5f;
    contributor.DepthShape[1] = 0.0f;
    contributor.DepthShape[2] = 1.0f;

    depthCache.SetSeabeds(&seabed, 1, &contributor, 1, 0.0f, kDepthBandSaturationMeters);

    float32 depth = 0.0f;
    EXPECT_TRUE(depthCache.SampleDepth(0.0f, 0.0f, depth));
    EXPECT_NEAR(depth, 1.5f, 1e-5f);
    EXPECT_TRUE(depthCache.SampleDepth(5.0f, 5.0f, depth));
    EXPECT_NEAR(depth, 8.0f, 1e-5f);
}

// A feathered depth band ramps through the depth where the shallow terms
// saturate and continues its bank slope one feather past the edge, never
// stepping to the deep-water sentinel there, so the cascade can reconstruct
// its edge.
TEST(OceanQueryTests, DepthContributorFeatherRampsThroughTheSaturationDepth)
{
    OceanSeabedDepth depthCache;
    OceanDepthContributorGPU contributor{};
    contributor.OriginExtent[2] = 4.0f;
    contributor.OriginExtent[3] = 4.0f;
    contributor.DepthShape[0] = 2.0f;
    contributor.DepthShape[1] = 2.0f;
    contributor.DepthShape[2] = 0.0f;
    depthCache.SetSeabeds(nullptr, 0, &contributor, 1, 0.0f, kDepthBandSaturationMeters);

    float32 depth = 0.0f;
    ASSERT_TRUE(depthCache.SampleDepth(0.0f, 0.0f, depth));
    EXPECT_FLOAT_EQ(depth, 2.0f) << "full coverage inside the feather";
    ASSERT_TRUE(depthCache.SampleDepth(3.0f, 0.0f, depth));
    EXPECT_FLOAT_EQ(depth, (kDepthBandSaturationMeters + 2.0f) * 0.5f) << "half way through the feather";
    ASSERT_TRUE(depthCache.SampleDepth(5.0f, 0.0f, depth));
    EXPECT_FLOAT_EQ(depth, kDepthBandSaturationMeters + (kDepthBandSaturationMeters - 2.0f) * 0.5f)
        << "the bank slope continues half a feather outside the edge";
    EXPECT_FALSE(depthCache.SampleDepth(6.5f, 0.0f, depth)) << "and stops one feather outside it";
    EXPECT_FLOAT_EQ(OceanDepthBandDepth(20.0f, kDepthBandSaturationMeters, 0.5f, 2.0f), 20.0f)
        << "a band deeper than saturation has no edge ramp";
    EXPECT_GE(OceanDepthBandDepth(20.0f, kDepthBandSaturationMeters, -0.5f, 2.0f), kOceanDepthBandOutside)
        << "and no bank outside its edge";
}

TEST(OceanQueryTests, DepthCacheAssetSamplesAndRoundTrips)
{
    OceanDepthCacheAssetDesc desc{};
    desc.Width = 2;
    desc.Height = 2;
    desc.OriginX = 0.0f;
    desc.OriginZ = 0.0f;
    desc.SizeX = 2.0f;
    desc.SizeZ = 2.0f;
    desc.DeepWaterDepth = 60000.0f;

    OceanDepthCacheAsset cache;
    ASSERT_TRUE(cache.Reset(desc, {2.0f, 4.0f, 6.0f, 8.0f}));

    float32 depth = 0.0f;
    EXPECT_TRUE(cache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 2.0f, 1e-5f);
    EXPECT_TRUE(cache.SampleDepth(1.0f, 1.0f, depth));
    EXPECT_NEAR(depth, 5.0f, 1e-5f);
    EXPECT_FALSE(cache.SampleDepth(2.1f, 1.0f, depth));

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "GameEngine_OceanDepthCacheAsset_Test.oceandepth";
    std::filesystem::remove(path);
    ASSERT_TRUE(cache.SaveBinary(path));

    ByteBuffer bytes;
    ASSERT_TRUE(ReadFileBytesShared(path, bytes));
    OceanDepthCacheAsset loaded;
    ASSERT_TRUE(loaded.ParseBinary(std::span<const uint8>(bytes.Data(), bytes.Size())));
    EXPECT_TRUE(loaded.SampleDepth(1.0f, 1.0f, depth));
    EXPECT_NEAR(depth, 5.0f, 1e-5f);

    // A file cut short in its depths does not parse.
    OceanDepthCacheAsset truncated;
    std::string error;
    EXPECT_FALSE(truncated.ParseBinary(std::span<const uint8>(bytes.Data(), bytes.Size() - 1u), &error));
    EXPECT_EQ(error, "failed to read ocean depth cache data");
    for (size_t size = 0; size < bytes.Size(); ++size)
        EXPECT_FALSE(truncated.ParseBinary(std::span<const uint8>(bytes.Data(), size))) << size;

    // A header whose resolution asks for more depths than the file holds fails before it reserves them.
    std::vector<uint8> header(bytes.Data(), bytes.Data() + 48u);
    const uint32 hugeSide = 0xFFFFFFFFu;
    const uint64 hugeCount = static_cast<uint64>(hugeSide) * hugeSide;
    std::memcpy(header.data() + 12u, &hugeSide, sizeof(hugeSide));
    std::memcpy(header.data() + 16u, &hugeSide, sizeof(hugeSide));
    std::memcpy(header.data() + 40u, &hugeCount, sizeof(hugeCount));
    EXPECT_FALSE(truncated.ParseBinary(header, &error));
    EXPECT_EQ(error, "failed to read ocean depth cache data");
    std::filesystem::remove(path);
}

TEST(OceanQueryTests, DepthCacheCompositionMergesUnionAndOverlap)
{
    OceanDepthCacheAssetDesc wideDesc{};
    wideDesc.Width = 2;
    wideDesc.Height = 1;
    wideDesc.OriginX = 0.0f;
    wideDesc.OriginZ = 0.0f;
    wideDesc.SizeX = 2.0f;
    wideDesc.SizeZ = 1.0f;

    OceanDepthCacheAsset wide;
    ASSERT_TRUE(wide.Reset(wideDesc, {10.0f, 10.0f}));

    OceanDepthCacheAssetDesc shallowDesc{};
    shallowDesc.Width = 1;
    shallowDesc.Height = 1;
    shallowDesc.OriginX = 1.0f;
    shallowDesc.OriginZ = 0.0f;
    shallowDesc.SizeX = 1.0f;
    shallowDesc.SizeZ = 1.0f;

    OceanDepthCacheAsset shallow;
    ASSERT_TRUE(shallow.Reset(shallowDesc, {3.0f}));

    const OceanDepthCacheAsset caches[] = {wide, shallow};
    OceanDepthCacheAsset composed;
    ASSERT_TRUE(ComposeOceanDepthCaches(caches, 2, composed));

    const OceanDepthCacheAssetDesc& desc = composed.GetDesc();
    EXPECT_EQ(desc.Width, 2u);
    EXPECT_EQ(desc.Height, 1u);
    EXPECT_FLOAT_EQ(desc.OriginX, 0.0f);
    EXPECT_FLOAT_EQ(desc.SizeX, 2.0f);

    float32 depth = 0.0f;
    ASSERT_TRUE(composed.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 10.0f, 1e-5f);
    ASSERT_TRUE(composed.SampleDepth(1.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 3.0f, 1e-5f);
}

TEST(OceanQueryTests, SeabedDepthUsesAtlasPagesForFarApartSavedCaches)
{
    OceanDepthCacheAssetDesc leftDesc{};
    leftDesc.Width = 1;
    leftDesc.Height = 1;
    leftDesc.OriginX = 0.0f;
    leftDesc.OriginZ = 0.0f;
    leftDesc.SizeX = 1.0f;
    leftDesc.SizeZ = 1.0f;

    OceanDepthCacheAsset left;
    ASSERT_TRUE(left.Reset(leftDesc, {4.0f}));

    OceanDepthCacheAssetDesc rightDesc = leftDesc;
    rightDesc.OriginX = 20000.0f;
    rightDesc.OriginZ = 0.0f;

    OceanDepthCacheAsset right;
    ASSERT_TRUE(right.Reset(rightDesc, {7.0f}));

    const OceanDepthCacheAsset caches[] = {left, right};
    OceanDepthCacheAsset composed;
    EXPECT_FALSE(ComposeOceanDepthCaches(caches, 2u, composed));

    OceanSeabedDepth depthCache;
    const std::vector<std::shared_ptr<const OceanDepthCacheAsset>> set = {
        std::make_shared<OceanDepthCacheAsset>(caches[0]), std::make_shared<OceanDepthCacheAsset>(caches[1])};
    ASSERT_TRUE(depthCache.SetSavedDepthCaches(set));

    float32 depth = 0.0f;
    EXPECT_TRUE(depthCache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 4.0f, 1e-5f);
    EXPECT_TRUE(depthCache.SampleDepth(20000.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 7.0f, 1e-5f);
}

TEST(OceanQueryTests, OceanExtensionsMapToTheirAssetTypes)
{
    EXPECT_EQ(GetAssetTypeFromExtension(".oceandepth"), AssetType::OceanDepthCache);
    EXPECT_EQ(AssetTypeToString(AssetType::OceanDepthCache), "OceanDepthCache");
    EXPECT_TRUE(IsBinaryAssetType(AssetType::OceanDepthCache));

    const Vector<String> extensions = GetDefaultExtensionsForAssetType(AssetType::OceanDepthCache);
    EXPECT_NE(std::find(extensions.begin(), extensions.end(), ".oceandepth"), extensions.end());

    EXPECT_EQ(GetAssetTypeFromExtension(".oceanspectrum"), AssetType::OceanWaveSpectrum);
    EXPECT_EQ(AssetTypeToString(AssetType::OceanWaveSpectrum), "OceanWaveSpectrum");
    EXPECT_TRUE(IsTextBasedAssetType(AssetType::OceanWaveSpectrum));

    const Vector<String> spectrumExtensions =
        GetDefaultExtensionsForAssetType(AssetType::OceanWaveSpectrum);
    EXPECT_NE(std::find(spectrumExtensions.begin(), spectrumExtensions.end(), ".oceanspectrum"),
              spectrumExtensions.end());
}

TEST(OceanQueryTests, DepthCacheBakerSamplesHeightCallbackAtTexelCenters)
{
    OceanDepthCacheBakeDesc desc{};
    desc.Width = 2;
    desc.Height = 2;
    desc.OriginX = 0.0f;
    desc.OriginZ = 0.0f;
    desc.SizeX = 2.0f;
    desc.SizeZ = 2.0f;
    desc.SeaLevel = 0.0f;

    SlopedFloor floor{};
    floor.Base = -1.0f;
    floor.SlopeX = -1.0f;
    floor.SlopeZ = -2.0f;

    OceanDepthCacheAsset cache;
    ASSERT_TRUE(BakeOceanDepthCache(desc, &SampleSlopedFloor, &floor, cache));

    const std::vector<float32>& depths = cache.GetDepths();
    ASSERT_EQ(depths.size(), 4u);
    EXPECT_NEAR(depths[0], 2.5f, 1e-5f); // sample at (0.5, 0.5): floor = -2.5
    EXPECT_NEAR(depths[1], 3.5f, 1e-5f); // sample at (1.5, 0.5): floor = -3.5
    EXPECT_NEAR(depths[2], 4.5f, 1e-5f); // sample at (0.5, 1.5): floor = -4.5
    EXPECT_NEAR(depths[3], 5.5f, 1e-5f); // sample at (1.5, 1.5): floor = -5.5
}

TEST(OceanQueryTests, DepthCacheBakerSamplesHeightfieldSources)
{
    OceanDepthCacheBakeDesc desc{};
    desc.Width = 1;
    desc.Height = 1;
    desc.OriginX = 0.0f;
    desc.OriginZ = 0.0f;
    desc.SizeX = 1.0f;
    desc.SizeZ = 1.0f;
    desc.SeaLevel = 5.0f;

    const float32 samples[] = {0.2f, 0.2f, 0.2f, 0.2f};
    OceanDepthCacheHeightfieldSource source{};
    source.Samples = samples;
    source.Width = 2;
    source.Height = 2;
    source.OriginX = 0.0f;
    source.OriginZ = 0.0f;
    source.SizeX = 1.0f;
    source.SizeZ = 1.0f;
    source.HeightScale = 10.0f;
    source.WorldOriginY = -5.0f;
    source.Layers = GameEngine::Rendering::RenderLayerMask{0x1u};

    OceanDepthCacheAsset cache;
    ASSERT_TRUE(BakeOceanDepthCacheFromHeightfields(desc, &source, 1, GameEngine::Rendering::RenderLayerMask{0x1u}, cache));

    float32 depth = 0.0f;
    ASSERT_TRUE(cache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 8.0f, 1e-5f);
}

TEST(OceanQueryTests, DepthCacheBakerFiltersAndOverlapsHeightfieldLayers)
{
    OceanDepthCacheBakeDesc desc{};
    desc.Width = 1;
    desc.Height = 1;
    desc.OriginX = 0.0f;
    desc.OriginZ = 0.0f;
    desc.SizeX = 1.0f;
    desc.SizeZ = 1.0f;
    desc.SeaLevel = 0.0f;

    const float32 deepFloor[] = {-10.0f};
    const float32 shallowFloor[] = {-2.0f};
    OceanDepthCacheHeightfieldSource sources[2]{};
    sources[0].Samples = deepFloor;
    sources[0].Width = 1;
    sources[0].Height = 1;
    sources[0].SizeX = 1.0f;
    sources[0].SizeZ = 1.0f;
    sources[0].Layers = GameEngine::Rendering::RenderLayerMask{0x1u};
    sources[1] = sources[0];
    sources[1].Samples = shallowFloor;
    sources[1].Layers = GameEngine::Rendering::RenderLayerMask{0x2u};

    OceanDepthCacheAsset cache;
    float32 depth = 0.0f;

    ASSERT_TRUE(BakeOceanDepthCacheFromHeightfields(desc, sources, 2, GameEngine::Rendering::RenderLayerMask{0x1u}, cache));
    ASSERT_TRUE(cache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 10.0f, 1e-5f);

    ASSERT_TRUE(BakeOceanDepthCacheFromHeightfields(desc, sources, 2, GameEngine::Rendering::RenderLayerMask{0x2u}, cache));
    ASSERT_TRUE(cache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 2.0f, 1e-5f);

    ASSERT_TRUE(BakeOceanDepthCacheFromHeightfields(desc, sources, 2, GameEngine::Rendering::RenderLayerMask{0x3u}, cache));
    ASSERT_TRUE(cache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 2.0f, 1e-5f);
}

TEST(OceanQueryTests, DepthCacheBakerCapturesMeshGeometry)
{
    OceanDepthCacheBakeDesc desc{};
    desc.Width = 2;
    desc.Height = 2;
    desc.OriginX = 0.0f;
    desc.OriginZ = 0.0f;
    desc.SizeX = 2.0f;
    desc.SizeZ = 2.0f;
    desc.SeaLevel = 1.0f;

    const Mathematics::Vector3 positions[] = {
        {0.0f, -3.0f, 0.0f},
        {2.0f, -3.0f, 0.0f},
        {2.0f, -3.0f, 2.0f},
        {0.0f, -3.0f, 2.0f},
    };
    const uint32 indices[] = {0, 1, 2, 0, 2, 3};

    OceanDepthCacheMeshSource source{};
    source.Positions = positions;
    source.VertexCount = 4;
    source.Indices = indices;
    source.IndexCount = 6;
    source.Layers = GameEngine::Rendering::RenderLayerMask{0x1u};

    OceanDepthCacheAsset cache;
    ASSERT_TRUE(BakeOceanDepthCacheFromMeshes(desc, &source, 1, GameEngine::Rendering::RenderLayerMask{0x1u}, cache));

    const std::vector<float32>& depths = cache.GetDepths();
    ASSERT_EQ(depths.size(), 4u);
    for (float32 depth : depths)
        EXPECT_NEAR(depth, 4.0f, 1e-5f);
}

TEST(OceanQueryTests, DepthCacheBakerTransformsMeshSources)
{
    OceanDepthCacheBakeDesc desc{};
    desc.Width = 1;
    desc.Height = 1;
    desc.OriginX = 10.0f;
    desc.OriginZ = 20.0f;
    desc.SizeX = 1.0f;
    desc.SizeZ = 1.0f;
    desc.SeaLevel = 5.0f;

    const Mathematics::Vector3 positions[] = {
        {0.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 1.0f},
        {0.0f, 0.0f, 1.0f},
    };
    const uint32 indices[] = {0, 1, 2, 0, 2, 3};

    OceanDepthCacheMeshSource source{};
    source.Positions = positions;
    source.VertexCount = 4;
    source.Indices = indices;
    source.IndexCount = 6;
    source.UseLocalToWorld = true;
    source.LocalToWorld = Mathematics::MakeTranslation(Mathematics::Vector3(10.0f, -3.0f, 20.0f));

    OceanDepthCacheAsset cache;
    ASSERT_TRUE(BakeOceanDepthCacheFromMeshes(desc, &source, 1, GameEngine::Rendering::RenderLayerMask{0xFFFFFFFFu}, cache));

    float32 depth = 0.0f;
    ASSERT_TRUE(cache.SampleDepth(10.5f, 20.5f, depth));
    EXPECT_NEAR(depth, 8.0f, 1e-5f);
}

TEST(OceanQueryTests, DepthCacheBakerFiltersAndOverlapsMeshLayers)
{
    OceanDepthCacheBakeDesc desc{};
    desc.Width = 1;
    desc.Height = 1;
    desc.OriginX = 0.0f;
    desc.OriginZ = 0.0f;
    desc.SizeX = 1.0f;
    desc.SizeZ = 1.0f;
    desc.SeaLevel = 0.0f;

    const Mathematics::Vector3 deepPositions[] = {
        {0.0f, -10.0f, 0.0f},
        {1.0f, -10.0f, 0.0f},
        {1.0f, -10.0f, 1.0f},
        {0.0f, -10.0f, 1.0f},
    };
    const Mathematics::Vector3 shallowPositions[] = {
        {0.0f, -2.0f, 0.0f},
        {1.0f, -2.0f, 0.0f},
        {1.0f, -2.0f, 1.0f},
        {0.0f, -2.0f, 1.0f},
    };
    const uint32 indices[] = {0, 1, 2, 0, 2, 3};

    OceanDepthCacheMeshSource sources[2]{};
    sources[0].Positions = deepPositions;
    sources[0].VertexCount = 4;
    sources[0].Indices = indices;
    sources[0].IndexCount = 6;
    sources[0].Layers = GameEngine::Rendering::RenderLayerMask{0x1u};
    sources[1] = sources[0];
    sources[1].Positions = shallowPositions;
    sources[1].Layers = GameEngine::Rendering::RenderLayerMask{0x2u};

    OceanDepthCacheAsset cache;
    float32 depth = 0.0f;

    ASSERT_TRUE(BakeOceanDepthCacheFromMeshes(desc, sources, 2, GameEngine::Rendering::RenderLayerMask{0x1u}, cache));
    ASSERT_TRUE(cache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 10.0f, 1e-5f);

    ASSERT_TRUE(BakeOceanDepthCacheFromMeshes(desc, sources, 2, GameEngine::Rendering::RenderLayerMask{0x2u}, cache));
    ASSERT_TRUE(cache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 2.0f, 1e-5f);

    ASSERT_TRUE(BakeOceanDepthCacheFromMeshes(desc, sources, 2, GameEngine::Rendering::RenderLayerMask{0x3u}, cache));
    ASSERT_TRUE(cache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 2.0f, 1e-5f);
}

TEST(OceanQueryTests, SavedDepthCacheParticipatesInSeabedDepthSamples)
{
    OceanDepthCacheAssetDesc desc{};
    desc.Width = 2;
    desc.Height = 2;
    desc.OriginX = 0.0f;
    desc.OriginZ = 0.0f;
    desc.SizeX = 2.0f;
    desc.SizeZ = 2.0f;

    OceanDepthCacheAsset cache;
    ASSERT_TRUE(cache.Reset(desc, {4.0f, 4.0f, 4.0f, 4.0f}));

    OceanSeabedDepth depthCache;
    ASSERT_TRUE(depthCache.SetSavedDepthCache(std::make_shared<OceanDepthCacheAsset>(cache)));
    EXPECT_TRUE(depthCache.HasSeabeds());

    float32 depth = 0.0f;
    EXPECT_TRUE(depthCache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 4.0f, 1e-5f);
    EXPECT_FALSE(depthCache.SampleDepth(3.0f, 3.0f, depth));

    OceanSeabedGPU seabed{};
    seabed.OriginExtent[0] = 0.5f;
    seabed.OriginExtent[1] = 0.5f;
    seabed.OriginExtent[2] = 10.0f;
    seabed.OriginExtent[3] = 10.0f;
    seabed.HeightSlope[0] = -2.0f;
    depthCache.SetSeabeds(&seabed, 1, nullptr, 0, 0.0f, kDepthBandSaturationMeters);

    EXPECT_TRUE(depthCache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 2.0f, 1e-5f);
}

TEST(OceanQueryTests, RasterDepthCaptureMarksSeabedDepthAvailable)
{
    OceanSeabedDepth depthCache;
    EXPECT_FALSE(depthCache.HasSeabeds());

    const ::GameEngine::Rendering::TextureHandle texture{42u};
    const ::GameEngine::Rendering::SamplerHandle sampler{7u};
    depthCache.SetRasterDepthCapture(texture, sampler, -10.0f, -20.0f,
                                     100.0f, 200.0f, 500.0f);

    EXPECT_TRUE(depthCache.HasSeabeds());
    float32 depth = 0.0f;
    EXPECT_FALSE(depthCache.SampleDepth(0.0f, 0.0f, depth));

    depthCache.ClearRasterDepthCapture();
    EXPECT_FALSE(depthCache.HasSeabeds());

    depthCache.SetRasterDepthCapture(texture, sampler, 0.0f, 0.0f,
                                     0.0f, 100.0f, 500.0f);
    EXPECT_FALSE(depthCache.HasSeabeds());
}

// The frame path hands the seabed the loaded caches each update. The set it holds is kept with no heap
// request; a reloaded asset publishes new data, and that set is uploaded.
TEST(OceanQueryTests, AHeldSavedDepthCacheSetIsKeptWithoutHeapUntilItsDataChanges)
{
    OceanDepthCacheAssetDesc desc{};
    desc.Width = 2;
    desc.Height = 2;
    desc.SizeX = 2.0f;
    desc.SizeZ = 2.0f;
    auto first = std::make_shared<OceanDepthCacheAsset>();
    ASSERT_TRUE(first->Reset(desc, {3.0f, 3.0f, 3.0f, 3.0f}));
    auto second = std::make_shared<OceanDepthCacheAsset>();
    ASSERT_TRUE(second->Reset(desc, {7.0f, 7.0f, 7.0f, 7.0f}));

    std::vector<std::shared_ptr<const OceanDepthCacheAsset>> set = {first};
    OceanSeabedDepth depthCache;
    ASSERT_TRUE(depthCache.SetSavedDepthCacheSet(set));
    float32 depth = 0.0f;
    EXPECT_TRUE(depthCache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 3.0f, 1e-5f);

    std::uint64_t requests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        EXPECT_TRUE(depthCache.SetSavedDepthCacheSet(set));
        requests = scope.Count();
    }
    EXPECT_EQ(requests, 0u);

    set[0] = second;
    ASSERT_TRUE(depthCache.SetSavedDepthCacheSet(set));
    EXPECT_TRUE(depthCache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 7.0f, 1e-5f);
}

// The seabed holds a new set through the loaded data's shared pointers: it makes fewer heap requests than the set
// has caches, so no cache's depths are copied.
TEST(OceanQueryTests, ANewSavedDepthCacheSetCopiesNoDepths)
{
    OceanDepthCacheAssetDesc desc{};
    desc.Width = 2;
    desc.Height = 2;
    desc.SizeX = 1.0f;
    desc.SizeZ = 1.0f;
    std::vector<std::shared_ptr<const OceanDepthCacheAsset>> set;
    for (uint32 i = 0; i < 4u; ++i)
    {
        desc.OriginX = static_cast<float32>(i);
        auto cache = std::make_shared<OceanDepthCacheAsset>();
        ASSERT_TRUE(cache->Reset(desc, {2.0f, 2.0f, 2.0f, 2.0f}));
        set.push_back(std::move(cache));
    }

    OceanSeabedDepth depthCache;
    std::uint64_t requests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        ASSERT_TRUE(depthCache.SetSavedDepthCacheSet(set));
        requests = scope.Count();
    }
    EXPECT_LT(requests, set.size());
    float32 depth = 0.0f;
    EXPECT_TRUE(depthCache.SampleDepth(3.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 2.0f, 1e-5f);
}

TEST(OceanQueryTests, SavedDepthCacheSetComposesMultipleCaches)
{
    OceanDepthCacheAssetDesc leftDesc{};
    leftDesc.Width = 1;
    leftDesc.Height = 1;
    leftDesc.OriginX = 0.0f;
    leftDesc.OriginZ = 0.0f;
    leftDesc.SizeX = 1.0f;
    leftDesc.SizeZ = 1.0f;

    OceanDepthCacheAssetDesc rightDesc = leftDesc;
    rightDesc.OriginX = 1.0f;

    auto left = std::make_shared<OceanDepthCacheAsset>();
    ASSERT_TRUE(left->Reset(leftDesc, {9.0f}));
    auto right = std::make_shared<OceanDepthCacheAsset>();
    ASSERT_TRUE(right->Reset(rightDesc, {4.0f}));

    // A null entry is a cache that is still loading; the set holds the others.
    const std::shared_ptr<const OceanDepthCacheAsset> set[] = {left, nullptr, right};
    OceanSeabedDepth depthCache;
    ASSERT_TRUE(depthCache.SetSavedDepthCacheSet(set));

    float32 depth = 0.0f;
    ASSERT_TRUE(depthCache.SampleDepth(0.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 9.0f, 1e-5f);
    ASSERT_TRUE(depthCache.SampleDepth(1.5f, 0.5f, depth));
    EXPECT_NEAR(depth, 4.0f, 1e-5f);
}

TEST(OceanQueryTests, FFTCollisionAssetBakesSamplesAndRoundTrips)
{
    OceanFFTCollisionAssetDesc desc{};
    desc.Resolution = 8u;
    desc.FrameCount = 4u;
    desc.TimeResolution = 0.25f;
    desc.LoopPeriod = 1.0f;
    desc.LoopLength = 8.0f;
    desc.SmallestWavelength = 1.0f;
    desc.SpatialResolution = 1.0f;
    desc.SeaLevel = 3.0f;
    desc.SpectrumHash = 0x12345678u;

    float32 period = desc.LoopLength;
    OceanFFTCollisionAsset asset;
    ASSERT_TRUE(BakeOceanFFTCollision(desc, &SamplePeriodicCollision, &period, asset));
    EXPECT_TRUE(asset.IsCompatible(desc.SpectrumHash));
    EXPECT_FALSE(asset.IsCompatible(desc.SpectrumHash + 1u));

    OceanSurfaceSample sample{};
    ASSERT_TRUE(asset.SampleSurface({2.0, 0.0, 0.0}, 0.0f, sample));
    EXPECT_TRUE(sample.Valid);
    EXPECT_EQ(sample.Source, OceanQuerySource::BakedFFTCPU);
    EXPECT_NEAR(sample.Height, 4.0f, 1e-4f);
    EXPECT_NEAR(sample.VelocityWS[1], 0.0f, 0.1f);

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "GameEngine_OceanFFTCollision_Test.oceanfft";
    std::filesystem::remove(path);
    ASSERT_TRUE(asset.SaveBinary(path));
    ByteBuffer bytes;
    ASSERT_TRUE(ReadFileBytesShared(path, bytes));
    OceanFFTCollisionAsset loaded;
    ASSERT_TRUE(loaded.ParseBinary(std::span<const uint8>(bytes.Data(), bytes.Size())));
    OceanSurfaceSample roundTrip{};
    ASSERT_TRUE(loaded.SampleSurface({2.0, 0.0, 0.0}, 0.0f, roundTrip));
    EXPECT_NEAR(roundTrip.Height, sample.Height, 1e-5f);

    // A file cut short in its samples does not parse.
    OceanFFTCollisionAsset truncated;
    std::string error;
    EXPECT_FALSE(truncated.ParseBinary(std::span<const uint8>(bytes.Data(), bytes.Size() - 1u), &error));
    EXPECT_EQ(error, "truncated ocean FFT collision samples");
    for (size_t size = 0; size < bytes.Size(); ++size)
        EXPECT_FALSE(truncated.ParseBinary(std::span<const uint8>(bytes.Data(), size))) << size;

    // A header at the largest resolution and frame count with no samples fails before it reserves them.
    const size_t headerSize = bytes.Size() - 8u * 8u * 4u * sizeof(OceanFFTDisplacementSample);
    std::vector<uint8> header(bytes.Data(), bytes.Data() + headerSize);
    const uint32 largest = 4096u;
    std::memcpy(header.data() + headerSize - 40u, &largest, sizeof(largest)); // Resolution
    std::memcpy(header.data() + headerSize - 36u, &largest, sizeof(largest)); // FrameCount
    EXPECT_FALSE(truncated.ParseBinary(header, &error));
    EXPECT_EQ(error, "truncated ocean FFT collision samples");
    std::filesystem::remove(path);
}

// The spectrum hash is FNV-1a over the 256 bytes of the FFT packet with Time set to zero, from the start value
// 1469598103934665603. A baked collision file stores it, so these values must not change.
TEST(OceanQueryTests, FFTCollisionSpectrumHashKeepsItsStoredValues)
{
    OceanFFTParamsGPU defaults{};
    EXPECT_EQ(OceanFFTCollisionAsset::ComputeSpectrumHash(defaults), 16491064723296223689ull);
    defaults.Time = 12.5f;
    EXPECT_EQ(OceanFFTCollisionAsset::ComputeSpectrumHash(defaults), 16491064723296223689ull) << "Time is not hashed";

    std::array<uint8, sizeof(OceanFFTParamsGPU)> bytes{};
    for (size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<uint8>(i);
    OceanFFTParamsGPU pattern{};
    std::memcpy(&pattern, bytes.data(), bytes.size());
    EXPECT_EQ(OceanFFTCollisionAsset::ComputeSpectrumHash(pattern), 13765338516094198279ull)
        << "every byte value from 0 to 255";
}

TEST(OceanQueryTests, CollisionProviderReusesOwnerAndKeepsLastCompletedResult)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    OceanParamsGPU params{};
    params.GerstnerWaveCount = 1u;
    params.Waves[0].DirectionX = 1.0f;
    params.Waves[0].Amplitude = 1.0f;
    params.Waves[0].Wavelength = 4.0f;
    params.Waves[0].Speed = 1.0f;
    feature.SetParams(params);

    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    provider.SetMode(OceanCollisionProviderMode::AnalyticGerstner);
    Mathematics::WorldPosition points[2] = {{1.0, 0.0, 0.0}, {2.0, 0.0, 0.0}};
    OceanCollisionQueryDesc query{};
    query.Owner = 77u;
    query.Points = points;
    query.Count = 2u;
    query.Fields = OceanQueryField::All;
    const OceanCollisionQueryHandle first = provider.Submit(query);
    ASSERT_NE(first, 0u);
    EXPECT_EQ(provider.GetStatus(first), OceanQueryStatus::NotReady);
    provider.Update();
    EXPECT_EQ(provider.GetStatus(first), OceanQueryStatus::Success);

    OceanSurfaceSample completed[2]{};
    uint32 count = 0u;
    ASSERT_TRUE(provider.CopyResults(first, completed, nullptr, 2u, &count));
    EXPECT_EQ(count, 2u);
    const float32 priorHeight = completed[0].Height;

    params.Time = 0.5f;
    feature.SetParams(params);
    const OceanCollisionQueryHandle reused = provider.Submit(query);
    EXPECT_EQ(reused, first);
    EXPECT_EQ(provider.GetStatus(first), OceanQueryStatus::NotReady);
    // Pending work does not hide the last accurate buffer.
    ASSERT_TRUE(provider.CopyResults(first, completed, nullptr, 2u));
    EXPECT_NEAR(completed[0].Height, priorHeight, 1e-5f);
    provider.Update();
    ASSERT_TRUE(provider.CopyResults(first, completed, nullptr, 2u));
    EXPECT_NE(completed[0].Height, priorHeight);
    EXPECT_NE(completed[0].VelocityWS[1], 0.0f);
}

namespace
{
constexpr float32 kFrameSeconds = 1.0f / 60.0f;
const float32 kDefaultLinearDrag = Components::OceanBuoyancy{}.LinearDrag;
const float32 kDefaultProbeRadius = Components::OceanBuoyancy{}.ProbeRadius;
const float32 kDefaultBodyDamping = Components::PhysicsBody{}.linearDamping;
constexpr float32 kPushSpeed = 5.0f;
constexpr float32 kStoppedSpeed = 0.1f;
constexpr uint32 kCoastFrames = 1800u; // 30 s
constexpr uint32 kFramesPerSecond = 60u;

struct CoastRecord
{
    float32 SpeedAfterOneSecond = 0.0f;
    float32 SpeedAfterFiveSeconds = 0.0f;
    float32 FastestSpeed = 0.0f;
    float32 SecondsToStop = -1.0f;
    float32 Distance = 0.0f;
};

// The probe footprint of OceanBuoyancySystem around a body at (x, 0) with no rotation.
void FillBuoyancyProbes(float32 x, Mathematics::WorldPosition (&points)[4])
{
    const Mathematics::Vector2 kCorners[4] = {{1.0f, 1.0f}, {1.0f, -1.0f}, {-1.0f, 1.0f}, {-1.0f, -1.0f}};
    for (uint32 i = 0u; i < 4u; ++i)
        points[i] = {x + kCorners[i].x * kDefaultProbeRadius, 0.0, kCorners[i].y * kDefaultProbeRadius};
}

// A body pushed along +X on calm water, all four probes submerged, unit mass. One frame is the
// physics step (semi-implicit Euler, then the body's damping), the extraction (ocean time,
// provider Update) and the buoyancy pass (copy, the drag of OceanBuoyancySystem, Submit).
CoastRecord CoastOnCalmWater(float32 oceanTimeScale)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    OceanParamsGPU params{};
    feature.SetParams(params);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());

    CoastRecord record{};
    float32 x = 0.0f;
    float32 speed = kPushSpeed;
    float32 acceleration = 0.0f;
    OceanCollisionQueryHandle handle = 0u;
    for (uint32 frame = 1u; frame <= kCoastFrames; ++frame)
    {
        speed += acceleration * kFrameSeconds;
        speed *= std::max(0.0f, 1.0f - kDefaultBodyDamping * kFrameSeconds);
        x += speed * kFrameSeconds;

        params.Time = static_cast<float32>(frame) * kFrameSeconds * oceanTimeScale;
        feature.SetParams(params);
        provider.SetTimeRate(oceanTimeScale);
        provider.Update();

        Mathematics::WorldPosition points[4]{};
        FillBuoyancyProbes(x, points);
        OceanSurfaceSample water[4]{};
        OceanCurrentSample current[4]{};
        uint32 count = 0u;
        if (handle == 0u || !provider.CopyResults(handle, water, current, 4u, &count) || count != 4u)
            feature.SampleSurfaces(points, 4u, water);
        OceanCollisionQueryDesc query{};
        query.Owner = 21u;
        query.MinimumSpatialLength = kDefaultProbeRadius * 0.5f;
        query.Points = points;
        query.Count = 4u;
        query.Fields = OceanQueryField::All;
        handle = provider.Submit(query);

        constexpr uint32 kSubmerged = 4u;
        float32 waterSpeed = 0.0f;
        for (uint32 i = 0u; i < kSubmerged; ++i)
            waterSpeed += water[i].VelocityWS.x + current[i].FlowX;
        const float32 submergedFraction = static_cast<float32>(kSubmerged) * 0.25f;
        acceleration = -kDefaultLinearDrag * submergedFraction *
                       (speed - waterSpeed / static_cast<float32>(kSubmerged));

        if (frame == kFramesPerSecond)
            record.SpeedAfterOneSecond = speed;
        if (frame == 5u * kFramesPerSecond)
            record.SpeedAfterFiveSeconds = speed;
        record.FastestSpeed = std::max(record.FastestSpeed, speed);
        if (record.SecondsToStop < 0.0f && std::abs(speed) < kStoppedSpeed)
            record.SecondsToStop = static_cast<float32>(frame) * kFrameSeconds;
    }
    record.Distance = x;
    return record;
}

// The decay of a body on still water under the default drag (first-order, 1 s time constant)
// with the body's own damping, from a deterministic run of the frame loop above.
constexpr float32 kStillWaterSpeedAfterOneSecond = 1.7644f;
constexpr float32 kStillWaterSpeedAfterFiveSeconds = 0.0256f;
constexpr float32 kStillWaterSecondsToStop = 3.717f;
constexpr float32 kStillWaterDistance = 4.762f;
// The record holds four decimals for a speed and three for a distance or a time.
constexpr float32 kSpeedTolerance = 1e-3f;
constexpr float32 kDistanceTolerance = 5e-3f;

void ExpectStillWaterCoast(const CoastRecord& record)
{
    EXPECT_NEAR(record.SpeedAfterOneSecond, kStillWaterSpeedAfterOneSecond, kSpeedTolerance);
    EXPECT_NEAR(record.SpeedAfterFiveSeconds, kStillWaterSpeedAfterFiveSeconds, kSpeedTolerance);
    EXPECT_NEAR(record.SecondsToStop, kStillWaterSecondsToStop, kFrameSeconds);
    EXPECT_NEAR(record.Distance, kStillWaterDistance, kDistanceTolerance);
}

// One Gerstner wave of 0.5 m along +X.
OceanParamsGPU HalfMeterWave()
{
    OceanParamsGPU params{};
    params.GerstnerWaveCount = 1u;
    params.Waves[0].DirectionX = 1.0f;
    params.Waves[0].DirectionZ = 0.0f;
    params.Waves[0].Amplitude = 0.5f;
    params.Waves[0].Wavelength = 20.0f;
    params.Waves[0].Steepness = 0.5f;
    params.Waves[0].Speed = 1.0f;
    params.ChoppyScale = 1.0f;
    return params;
}

// Closed-form velocity of the HalfMeterWave surface at the fixed point x, in meters per ocean second.
Mathematics::Vector3 HalfMeterWaveVelocity(const OceanParamsGPU& params, double x, double oceanTime)
{
    const GerstnerWave& wave = params.Waves[0];
    constexpr double kTwoPi = 2.0 * std::numbers::pi;
    constexpr double kGravity = 9.81; // m/s^2, as OceanWaveSample.h
    const double waveNumber = kTwoPi / wave.Wavelength;
    const double angularFrequency = waveNumber * std::sqrt(kGravity / waveNumber) * wave.Speed;
    const double phase = waveNumber * x + oceanTime * angularFrequency;
    const double horizontal = wave.Steepness * params.ChoppyScale;
    return Mathematics::Vector3(
        static_cast<float32>(-horizontal * wave.Amplitude * angularFrequency * std::sin(phase)),
        static_cast<float32>(wave.Amplitude * angularFrequency * std::cos(phase)), 0.0f);
}

OceanCollisionQueryHandle SubmitOnePoint(OceanFeatureCollisionProvider& provider,
                                         OceanCollisionOwnerId owner, Mathematics::WorldPosition point)
{
    OceanCollisionQueryDesc query{};
    query.Owner = owner;
    query.Points = &point;
    query.Count = 1u;
    query.Fields = OceanQueryField::All;
    return provider.Submit(query);
}

OceanSurfaceSample CopyOnePoint(const OceanFeatureCollisionProvider& provider,
                                OceanCollisionQueryHandle handle)
{
    OceanSurfaceSample sample{};
    provider.CopyResults(handle, &sample, nullptr, 1u);
    return sample;
}

// A probe that starts at (3, 2) and moves along +X at the push speed.
Mathematics::WorldPosition MovingProbeAt(uint32 frame)
{
    constexpr float32 kStartX = 3.0f;
    constexpr float32 kProbeZ = 2.0f;
    return {kStartX + static_cast<float32>(frame) * kFrameSeconds * kPushSpeed, 0.0, kProbeZ};
}

// The analytic wave velocity at `point`, with the phases of its sector, as the collision provider reads it.
Mathematics::Vector3 AnalyticWaveVelocity(const OceanParamsGPU& params, const Mathematics::WorldPosition& point)
{
    const OceanQuerySectorPoint split = SplitOceanQueryPoint(point);
    return SampleOceanWaveVelocity(params,
                                   ComputeOceanGerstnerSectorPhases(params, split.SectorOriginX, split.SectorOriginZ),
                                   split.LocalX, split.LocalZ);
}
} // namespace

TEST(OceanQueryTests, PushedBodyOnCalmWaterStopsUnderTheDefaultDrag)
{
    const CoastRecord record = CoastOnCalmWater(1.0f);
    ExpectStillWaterCoast(record);
}

TEST(OceanQueryTests, SlowOceanClockDoesNotSpeedUpAFloatingBody)
{
    constexpr float32 kHalfSpeedOcean = 0.5f;
    const CoastRecord record = CoastOnCalmWater(kHalfSpeedOcean);
    EXPECT_LE(record.FastestSpeed, kPushSpeed);
    ExpectStillWaterCoast(record);
}

TEST(OceanQueryTests, MovingProbeReadsTheWaterVelocityOfAProbeAtRest)
{
    constexpr OceanCollisionOwnerId kMovingOwner = 31u;
    // Two owners take turns: each rests for two frames on the point the moving probe
    // reaches on the second frame.
    constexpr OceanCollisionOwnerId kRestingOwners[2] = {32u, 33u};
    constexpr uint32 kFrames = 600u;
    constexpr float32 kVelocityTolerance = 1e-3f;
    for (OceanCollisionProviderMode mode :
         {OceanCollisionProviderMode::Auto, OceanCollisionProviderMode::AnalyticGerstner})
    {
        SCOPED_TRACE(static_cast<uint32>(mode));
        OceanRenderFeature feature;
        feature.SetHasOcean(true);
        OceanParamsGPU params = HalfMeterWave();
        feature.SetParams(params);
        auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
        provider.SetMode(mode);

        float32 largestDifference = 0.0f;
        float32 largestVerticalDifference = 0.0f;
        float32 largestError = 0.0f;
        for (uint32 frame = 0u; frame < kFrames; ++frame)
        {
            params.Time = static_cast<float32>(frame) * kFrameSeconds;
            feature.SetParams(params);
            const Mathematics::WorldPosition point = MovingProbeAt(frame);
            SubmitOnePoint(provider, kRestingOwners[(frame + 1u) % 2u], MovingProbeAt(frame + 1u));
            const OceanCollisionQueryHandle restingHandle =
                SubmitOnePoint(provider, kRestingOwners[frame % 2u], point);
            const OceanCollisionQueryHandle movingHandle = SubmitOnePoint(provider, kMovingOwner, point);
            provider.Update();
            const OceanSurfaceSample moving = CopyOnePoint(provider, movingHandle);
            const OceanSurfaceSample resting = CopyOnePoint(provider, restingHandle);
            if (frame == 0u)
                continue;
            ASSERT_TRUE(moving.Valid);
            ASSERT_TRUE(resting.Valid);
            const Mathematics::Vector3 water = HalfMeterWaveVelocity(params, point.X, params.Time);
            for (uint32 axis = 0u; axis < 3u; ++axis)
            {
                largestDifference = std::max(largestDifference,
                                             std::abs(moving.VelocityWS[axis] - resting.VelocityWS[axis]));
                largestError = std::max(largestError, std::abs(moving.VelocityWS[axis] - water[axis]));
            }
            largestVerticalDifference = std::max(largestVerticalDifference,
                                                 std::abs(moving.VelocityWS.y - resting.VelocityWS.y));
        }
        EXPECT_LE(largestVerticalDifference, kVelocityTolerance);
        EXPECT_LE(largestDifference, kVelocityTolerance);
        EXPECT_LE(largestError, kVelocityTolerance);
    }
}

TEST(OceanQueryTests, OceanTimeScaleSlowsTheWaterVelocity)
{
    constexpr float32 kHalfSpeedOcean = 0.5f;
    constexpr uint32 kFrames = 600u;
    constexpr float32 kVelocityTolerance = 1e-3f;
    const Mathematics::WorldPosition point{3.0, 0.0, 2.0};
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    OceanParamsGPU params = HalfMeterWave();
    feature.SetParams(params);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    provider.SetTimeRate(kHalfSpeedOcean);

    float32 largestError = 0.0f;
    for (uint32 frame = 0u; frame < kFrames; ++frame)
    {
        params.Time = static_cast<float32>(frame) * kFrameSeconds * kHalfSpeedOcean;
        feature.SetParams(params);
        const OceanCollisionQueryHandle handle = SubmitOnePoint(provider, 41u, point);
        provider.Update();
        const OceanSurfaceSample sample = CopyOnePoint(provider, handle);
        if (frame == 0u)
            continue;
        ASSERT_TRUE(sample.Valid);
        const Mathematics::Vector3 water =
            HalfMeterWaveVelocity(params, point.X, params.Time) * kHalfSpeedOcean;
        for (uint32 axis = 0u; axis < 3u; ++axis)
            largestError = std::max(largestError, std::abs(sample.VelocityWS[axis] - water[axis]));
    }
    EXPECT_LE(largestError, kVelocityTolerance);
}

namespace
{
// Three oblique waves with a chop below 1.
OceanParamsGPU ThreeObliqueWaves()
{
    OceanParamsGPU params{};
    params.SeaLevel = 1.0f;
    params.ChoppyScale = 0.6f;
    params.GerstnerWaveCount = 3u;
    params.Waves[0] = GerstnerWave{1.0f, 0.3f, 0.5f, 20.0f, 0.5f, 1.0f};
    params.Waves[1] = GerstnerWave{-0.4f, 1.0f, 0.3f, 9.0f, 0.8f, 1.3f};
    params.Waves[2] = GerstnerWave{0.7f, -0.7f, 0.15f, 4.0f, 0.3f, 0.8f};
    return params;
}

const Mathematics::WorldPosition kObliqueWavePoints[] = {{3.0, 0.0, 2.0}, {-17.5, 0.0, 40.25}, {120.0, 0.0, -60.0}};
const float32 kObliqueWaveTimes[] = {0.3f, 5.7f, 41.0f};

// A readback-shaped sample of the HalfMeterWave height field at the fixed point (x, z): the
// position is the query point and the normal comes from the exact slope.
OceanSurfaceSample HalfMeterWaveReadback(const OceanParamsGPU& params, float32 x, float32 z)
{
    const GerstnerWave& wave = params.Waves[0];
    const float32 waveNumber = 2.0f * Mathematics::Pi / wave.Wavelength;
    const float32 angularFrequency = waveNumber * std::sqrt(kGerstnerGravity / waveNumber) * wave.Speed;
    const float32 phase = waveNumber * x + params.Time * angularFrequency;
    const float32 slope = wave.Amplitude * waveNumber * std::cos(phase);
    OceanSurfaceSample sample{};
    sample.Valid = true;
    sample.Source = OceanQuerySource::BakedHeightField;
    sample.PositionWS = Mathematics::WorldPosition{x, params.SeaLevel + wave.Amplitude * std::sin(phase), z};
    sample.NormalWS = Mathematics::Vector3(-slope, 1.0f, 0.0f).Normalize();
    return sample;
}

// A readback-shaped sample of the static plane height = 1 + 0.2 x + 0.1 z.
OceanSurfaceSample TiltedPlaneReadback(float32 x, float32 z)
{
    constexpr float32 kSlopeX = 0.2f;
    constexpr float32 kSlopeZ = 0.1f;
    OceanSurfaceSample sample{};
    sample.Valid = true;
    sample.Source = OceanQuerySource::GPUQuery;
    sample.PositionWS = Mathematics::WorldPosition{x, 1.0f + kSlopeX * x + kSlopeZ * z, z};
    sample.NormalWS = Mathematics::Vector3(-kSlopeX, 1.0f, -kSlopeZ).Normalize();
    return sample;
}
} // namespace

// The analytic wave velocity is the time derivative of the displacement that
// SampleOceanSurfaceAnalytic returns, on every axis, for oblique waves with chop.
TEST(OceanQueryTests, WaveVelocityIsTheTimeDerivativeOfTheAnalyticSample)
{
    constexpr float32 kTimeStep = 0.01f;
    constexpr float32 kVelocityTolerance = 2e-3f;
    const OceanParamsGPU params = ThreeObliqueWaves();
    float32 largestError = 0.0f;
    for (const Mathematics::WorldPosition& point : kObliqueWavePoints)
    {
        for (const float32 time : kObliqueWaveTimes)
        {
            OceanParamsGPU before = params;
            OceanParamsGPU now = params;
            OceanParamsGPU after = params;
            before.Time = time - kTimeStep;
            now.Time = time;
            after.Time = time + kTimeStep;
            const OceanSurfaceSample earlier = SampleOceanSurfaceAnalytic(before, point);
            const OceanSurfaceSample later = SampleOceanSurfaceAnalytic(after, point);
            const Mathematics::Vector3 velocity = AnalyticWaveVelocity(now, point);
            for (uint32 axis = 0u; axis < 3u; ++axis)
            {
                const float32 difference =
                    (later.DisplacementWS[axis] - earlier.DisplacementWS[axis]) / (2.0f * kTimeStep);
                largestError = std::max(largestError, std::abs(difference - velocity[axis]));
            }
        }
    }
    EXPECT_LE(largestError, kVelocityTolerance);
}

namespace
{
// The Gerstner wave sum written out in one loop with literal constants: height, displacement X
// and displacement Z at (x, z). It is the reference for the samplers' bits.
Mathematics::Vector3 DirectGerstnerWaveSum(const OceanParamsGPU& p, float32 x, float32 z)
{
    Mathematics::Vector3 result(p.SeaLevel, 0.0f, 0.0f);
    const uint32 count = std::min<uint32>(p.GerstnerWaveCount, kMaxGerstnerWaves);
    for (uint32 i = 0; i < count; ++i)
    {
        const GerstnerWave& w = p.Waves[i];
        float32 dx = w.DirectionX;
        float32 dz = w.DirectionZ;
        const float32 dlen = std::sqrt(dx * dx + dz * dz);
        if (dlen < 1e-4f)
            continue;
        dx /= dlen;
        dz /= dlen;
        const float32 k = 2.0f * std::numbers::pi_v<float> / std::max(w.Wavelength, 1e-3f);
        const float32 c = std::sqrt(9.81f / k) * w.Speed;
        const float32 wf = k * c;
        const float32 phase = k * (dx * x + dz * z) + p.Time * wf;
        result.x += w.Amplitude * std::sin(phase);
        const float32 d = w.Steepness * p.ChoppyScale * w.Amplitude * std::cos(phase);
        result.y += d * dx;
        result.z += d * dz;
    }
    return result;
}
} // namespace

// The wave height and the horizontal displacement have the exact bits of the direct wave sum,
// computed here with the same standard functions.
TEST(OceanQueryTests, WaveSamplersKeepTheirBits)
{
    OceanParamsGPU params = ThreeObliqueWaves();
    for (const Mathematics::WorldPosition& point : kObliqueWavePoints)
    {
        for (const float32 time : kObliqueWaveTimes)
        {
            SCOPED_TRACE(testing::Message() << point.X << ", " << point.Z << " at " << time);
            params.Time = time;
            float32 displacementX = 0.0f;
            float32 displacementZ = 0.0f;
            // The points are within 512 m of the origin: their sector is the sector of the origin, whose phases are 0.
            const float32 x = static_cast<float32>(point.X);
            const float32 z = static_cast<float32>(point.Z);
            const OceanGerstnerSectorPhases originPhases{};
            SampleOceanHorizontalDisplacement(params, originPhases, x, z, displacementX, displacementZ);
            const Mathematics::Vector3 expected = DirectGerstnerWaveSum(params, x, z);
            EXPECT_EQ(std::bit_cast<uint32>(SampleOceanHeight(params, originPhases, x, z)),
                      std::bit_cast<uint32>(expected.x));
            EXPECT_EQ(std::bit_cast<uint32>(displacementX), std::bit_cast<uint32>(expected.y));
            EXPECT_EQ(std::bit_cast<uint32>(displacementZ), std::bit_cast<uint32>(expected.z));
        }
    }
}

// A sample that a typed Height input replaced, or that the vertical clamp holds, is flat on that
// axis, so it reports no vertical wave velocity; the horizontal wave velocity stays.
TEST(OceanQueryTests, FlattenedSampleReportsNoVerticalWaveVelocity)
{
    constexpr uint32 kFrames = 120u;
    constexpr float32 kVelocityTolerance = 1e-3f;
    const Mathematics::WorldPosition point{3.0, 0.0, 2.0};

    OceanInputDrawPacket flatten{};
    flatten.Family = OceanInputFamily::Height;
    flatten.Blend = OceanInputBlendMode::Replace;
    flatten.CenterX = static_cast<float32>(point.X);
    flatten.CenterZ = static_cast<float32>(point.Z);
    flatten.ExtentX = 10.0f;
    flatten.ExtentZ = 10.0f;
    flatten.Value = Mathematics::Vector4(0.0f, 1.0f, 0.0f, 0.0f); // absolute height 0: the sea level

    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    OceanParamsGPU params = HalfMeterWave();
    feature.SetParams(params);
    feature.SetTypedInputPackets({flatten});
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    float32 largestVertical = 0.0f;
    float32 largestHorizontalError = 0.0f;
    for (uint32 frame = 0u; frame < kFrames; ++frame)
    {
        params.Time = static_cast<float32>(frame) * kFrameSeconds;
        feature.SetParams(params);
        const OceanCollisionQueryHandle handle = SubmitOnePoint(provider, 61u, point);
        provider.Update();
        const OceanSurfaceSample sample = CopyOnePoint(provider, handle);
        ASSERT_TRUE(sample.Valid);
        largestVertical = std::max(largestVertical, std::abs(sample.VelocityWS.y));
        largestHorizontalError = std::max(
            largestHorizontalError,
            std::abs(sample.VelocityWS.x - HalfMeterWaveVelocity(params, point.X, params.Time).x));
    }
    EXPECT_LE(largestVertical, kVelocityTolerance) << "a replaced height";
    EXPECT_LE(largestHorizontalError, kVelocityTolerance);

    constexpr float32 kVerticalLimit = 0.1f;
    feature.SetTypedInputPackets({});
    params.MaxVerticalDisplacement = kVerticalLimit;
    uint32 heldFrames = 0u;
    largestVertical = 0.0f;
    for (uint32 frame = 0u; frame < kFrames; ++frame)
    {
        params.Time = static_cast<float32>(frame) * kFrameSeconds;
        feature.SetParams(params);
        const OceanCollisionQueryHandle handle = SubmitOnePoint(provider, 62u, point);
        provider.Update();
        const OceanSurfaceSample sample = CopyOnePoint(provider, handle);
        if (std::abs(sample.DisplacementWS.y) < kVerticalLimit)
            continue;
        ++heldFrames;
        largestVertical = std::max(largestVertical, std::abs(sample.VelocityWS.y));
    }
    EXPECT_GT(heldFrames, 0u);
    EXPECT_LE(largestVertical, kVelocityTolerance) << "a clamped height";
}

Components::WindVolume EastWind(float32 speed)
{
    Components::WindVolume wind{};
    wind.IsGlobal = true;
    wind.DirectionX = 1.0f;
    wind.DirectionZ = 0.0f;
    wind.Speed = speed;
    return wind;
}

TEST(OceanQueryTests, GeneratedWavesTravelWithTheWind)
{
    ECS::World world;
    const auto sea = world.CreateEntity();
    world.AddComponentImmediate(sea, Components::OceanSurface{});
    Components::OceanWaveSpectrum spectrum{};
    spectrum.DirectionalSpread = 0.0f;
    world.AddComponentImmediate(sea, spectrum);
    const auto air = world.CreateEntity();
    world.AddComponentImmediate(air, EastWind(8.0f));
    Engine::Renderer::WindFieldPublisher publisher;
    Engine::Renderer::RenderServices services;
    OceanExtractionSystem system(&services);
    for (const float32 direction : {1.0f, -1.0f})
    {
        SCOPED_TRACE(direction);
        world.GetComponentForWrite<Components::WindVolume>(air)->DirectionX = direction;
        publisher.Update(world, {}, 0.0);
        system.Update(world, kFrameSeconds);
        auto* feature = services.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        OceanFFTParamsGPU fft{};
        feature->GetFFT().FillParams(fft);
        EXPECT_FLOAT_EQ(fft.WindDirX, direction);
        OceanParamsGPU waves = feature->GetParams();
        // At the common zero crossing, time and downwind distance have opposite slopes.
        waves.Time = 0.0f;
        const float32 downwind = SampleOceanHeight(waves, {}, direction * 0.01f, 0.0f) - waves.SeaLevel;
        waves.Time = 0.01f;
        const float32 later = SampleOceanHeight(waves, {}, 0.0f, 0.0f) - waves.SeaLevel;
        EXPECT_LT(downwind * later, 0.0f);
    }
}

TEST(OceanQueryTests, NoWindVolumeLeavesTheSeaCalm)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanRenderer{});
    Engine::Renderer::RenderServices services;
    OceanExtractionSystem system(&services);
    system.Update(world, kFrameSeconds);
    auto* feature = services.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    const OceanParamsGPU waves = feature->GetParams();
    EXPECT_EQ(SampleOceanHeight(waves, {}, 0.0f, 0.0f), waves.SeaLevel);
    OceanFFTParamsGPU fft{};
    feature->GetFFT().FillParams(fft);
    EXPECT_EQ(fft.WindSpeed, 0.0f);
    EXPECT_EQ(waves.GerstnerWaveCount, 0u);
}

TEST(OceanQueryTests, SharedSpectrumUsesSustainedGlobalWindAtSeaLevel)
{
    ECS::World world;
    Components::OceanSurface sea{};
    sea.SeaLevel = 10.0f;
    const auto lake = world.CreateEntity();
    world.AddComponentImmediate(lake, sea);
    world.AddComponentImmediate(lake, Components::OceanRenderer{});
    world.AddComponentImmediate(lake, Components::OceanWaterBody{});
    Components::OceanWaveSpectrum profile{};
    profile.Multiplier = 0.3f;
    world.AddComponentImmediate(lake, profile);
    auto wind = EastWind(8.0f);
    wind.LayerCount = 1u;
    wind.Layers[0] = {10.0f, 90.0f, 6.0f};
    wind.Turbulence = 1.0f;
    world.AddComponentImmediate(world.CreateEntity(), wind);
    auto addition = EastWind(8.0f);
    addition.Weight = 0.5f;
    addition.BlendMode = Components::WindVolumeBlendMode::Additive;
    addition.Priority = 2;
    world.AddComponentImmediate(world.CreateEntity(), addition);
    Engine::Renderer::WindFieldPublisher publisher;
    Engine::Renderer::RenderServices services;
    OceanExtractionSystem system(&services);
    uint64 firstHash = 0;
    for (const auto clock : {0.0, 7.0})
    {
        publisher.Update(world, {}, clock);
        system.Update(world, kFrameSeconds);
        auto* feature = services.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        OceanFFTParamsGPU fft{};
        feature->GetFFT().FillParams(fft);
        const uint64 hash = OceanFFTCollisionAsset::ComputeSpectrumHash(fft);
        if (clock == 0.0)
            firstHash = hash;
        EXPECT_EQ(hash, firstHash);
        EXPECT_FLOAT_EQ(fft.Multiplier, profile.Multiplier);
        EXPECT_NEAR(fft.WindDirX * fft.WindSpeed, 4.0f, 1e-5f);
        EXPECT_NEAR(fft.WindDirZ * fft.WindSpeed, 6.0f, 1e-5f);
    }
}

TEST(OceanQueryTests, ShelterChangesOnlyTheLocalWaterSpectrum)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    world.AddComponentImmediate(world.CreateEntity(), EastWind(8.0f));
    const auto body = world.CreateEntity();
    Components::OceanWaterBody lake{};
    lake.UseLocalSpectrum = true;
    world.AddComponentImmediate(body, lake);
    world.AddComponentImmediate(body, Components::WorldTransform{});
    Components::OceanWaveSpectrum spectrum{};
    spectrum.DirectionalSpread = 0.0f;
    spectrum.Multiplier = 0.25f;
    world.AddComponentImmediate(body, spectrum);
    const auto shelter = world.CreateEntity();
    auto local = EastWind(0.0f);
    local.IsGlobal = false;
    local.BlendDistance = 0.0f;
    world.AddComponentImmediate(shelter, local);
    world.AddComponentImmediate(shelter, Components::WorldTransform{});
    Engine::Renderer::WindFieldPublisher publisher;
    Engine::Renderer::RenderServices services;
    OceanExtractionSystem system(&services);
    publisher.Update(world, {}, 0.0);
    system.Update(world, kFrameSeconds);
    auto* feature = services.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    OceanFFTParamsGPU fft{};
    feature->GetFFT().FillParams(fft);
    EXPECT_FLOAT_EQ(fft.WindSpeed, 8.0f);
    EXPECT_FLOAT_EQ(fft.Multiplier, Components::OceanWaveSpectrum{}.Multiplier);
    const auto sheltered = feature->SampleWaterBodyWaveOverride({}, 0.01f);
    EXPECT_EQ(sheltered.LocalHeight, 0.0f);
    EXPECT_EQ(sheltered.Weight, 0.0f);

    auto* draft = world.GetComponentForWrite<Components::WindVolume>(shelter);
    draft->Speed = 5.0f;
    draft->DirectionX = -1.0f;
    publisher.Update(world, {}, 1.0);
    system.Update(world, kFrameSeconds);
    const auto later = feature->SampleWaterBodyWaveOverride({}, 0.01f);
    const auto downwind = feature->SampleWaterBodyWaveOverride({-0.01, 0.0, 0.0}, 0.0f);
    EXPECT_LT(downwind.LocalHeight * later.LocalHeight, 0.0f);
    feature->GetFFT().FillParams(fft);
    EXPECT_FLOAT_EQ(fft.WindDirX, 1.0f);
    EXPECT_FLOAT_EQ(fft.WindSpeed, 8.0f);
}

// The extraction hands the ocean clock's rate to the provider: half-speed water at a time scale
// of 0.5, still water at a time scale of 0.
TEST(OceanQueryTests, ExtractionScalesTheWaterVelocityByTheOceanTimeScale)
{
    constexpr uint32 kAnalyticGerstnerProvider = 3u;
    constexpr float32 kVelocityTolerance = 1e-4f;
    constexpr float32 kSmallestWaveVelocity = 1e-2f;
    const Mathematics::WorldPosition point{3.0, 0.0, 2.0};
    for (const float32 timeScale : {0.5f, 0.0f})
    {
        SCOPED_TRACE(timeScale);
        ECS::World world;
        const ECS::EntityHandle ocean = world.CreateEntity();
        world.AddComponentImmediate(ocean, Components::OceanSurface{});
        Components::OceanRenderer renderer{};
        world.AddComponentImmediate(world.CreateEntity(), EastWind(8.0f));
        Engine::Renderer::WindFieldPublisher publisher;
        publisher.Update(world, {}, 0.0);
        renderer.TimeScale = timeScale;
        renderer.CollisionProvider = kAnalyticGerstnerProvider;
        world.AddComponentImmediate(ocean, renderer);

        Engine::Renderer::RenderServices rs;
        OceanExtractionSystem system(&rs);
        system.Update(world, kFrameSeconds);
        OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature->GetCollisionProvider());
        const OceanCollisionQueryHandle handle = SubmitOnePoint(provider, 71u, point);
        system.Update(world, kFrameSeconds);
        const OceanSurfaceSample sample = CopyOnePoint(provider, handle);
        ASSERT_TRUE(sample.Valid);

        const Mathematics::Vector3 wave = AnalyticWaveVelocity(feature->GetParams(), point);
        ASSERT_GT(std::abs(wave.x) + std::abs(wave.y) + std::abs(wave.z), kSmallestWaveVelocity);
        for (uint32 axis = 0u; axis < 3u; ++axis)
            EXPECT_NEAR(sample.VelocityWS[axis], wave[axis] * timeScale, kVelocityTolerance);
    }
}

// A readback carries no wave terms, so the vertical velocity comes from two readbacks of the same
// point: at rest and moving, it is the fixed-point rate of the surface height.
TEST(OceanQueryTests, ReadbackProbeReadsTheVerticalVelocityOfTheSurface)
{
    constexpr uint32 kFrames = 600u;
    constexpr float32 kVelocityTolerance = 1e-3f;
    constexpr float32 kProbeZ = 2.0f;
    OceanParamsGPU params = HalfMeterWave();
    for (const float32 probeSpeed : {0.0f, kPushSpeed})
    {
        SCOPED_TRACE(probeSpeed);
        float32 largestError = 0.0f;
        for (uint32 frame = 1u; frame < kFrames; ++frame)
        {
            const float32 previousX = 3.0f + static_cast<float32>(frame - 1u) * kFrameSeconds * probeSpeed;
            const float32 currentX = previousX + kFrameSeconds * probeSpeed;
            params.Time = static_cast<float32>(frame - 1u) * kFrameSeconds;
            const OceanReadbackPoint previous =
                MakeOceanReadbackPoint(HalfMeterWaveReadback(params, previousX, kProbeZ));
            params.Time = static_cast<float32>(frame) * kFrameSeconds;
            const OceanReadbackPoint current =
                MakeOceanReadbackPoint(HalfMeterWaveReadback(params, currentX, kProbeZ));
            const float32 velocity = ReadbackWaterVerticalVelocity(previous, current, kFrameSeconds, 1.0f);
            const double middleTime = static_cast<double>(params.Time) - 0.5 * kFrameSeconds;
            const double middleX = 0.5 * (static_cast<double>(previousX) + currentX);
            largestError = std::max(
                largestError, std::abs(velocity - HalfMeterWaveVelocity(params, middleX, middleTime).y));
        }
        EXPECT_LE(largestError, kVelocityTolerance);
    }
}

// A probe that moves over a static tilted readback surface reads still water: its own motion
// across the slope is not water velocity.
TEST(OceanQueryTests, ProbeMovingOverAStaticTiltedReadbackReadsStillWater)
{
    const Mathematics::Vector3 probeVelocity(5.0f, 0.0f, 3.0f);
    const OceanReadbackPoint previous = MakeOceanReadbackPoint(TiltedPlaneReadback(3.0f, 2.0f));
    const OceanReadbackPoint current = MakeOceanReadbackPoint(TiltedPlaneReadback(
        3.0f + probeVelocity.x * kFrameSeconds, 2.0f + probeVelocity.z * kFrameSeconds));
    EXPECT_NEAR(ReadbackWaterVerticalVelocity(previous, current, kFrameSeconds, 1.0f), 0.0f, 1e-4f);
}

// The readback velocity is zero without a previous readback of the same source, without forward
// ocean time, for an analytic sample and for a slope that is not finite.
TEST(OceanQueryTests, ReadbackVerticalVelocityIsZeroWhenAGuardFails)
{
    OceanParamsGPU params = HalfMeterWave();
    params.Time = 1.0f;
    const OceanSurfaceSample earlierSample = HalfMeterWaveReadback(params, 3.0f, 2.0f);
    params.Time += kFrameSeconds;
    const OceanSurfaceSample laterSample = HalfMeterWaveReadback(params, 3.0f, 2.0f);
    const OceanReadbackPoint earlier = MakeOceanReadbackPoint(earlierSample);
    const OceanReadbackPoint later = MakeOceanReadbackPoint(laterSample);
    ASSERT_GT(std::abs(ReadbackWaterVerticalVelocity(earlier, later, kFrameSeconds, 1.0f)), 0.1f);

    EXPECT_EQ(ReadbackWaterVerticalVelocity(OceanReadbackPoint{}, later, kFrameSeconds, 1.0f), 0.0f)
        << "no previous readback";
    OceanReadbackPoint otherSource = earlier;
    otherSource.Source = OceanQuerySource::GPUQuery;
    EXPECT_EQ(ReadbackWaterVerticalVelocity(otherSource, later, kFrameSeconds, 1.0f), 0.0f)
        << "a source change";
    EXPECT_EQ(ReadbackWaterVerticalVelocity(earlier, later, 0.0f, 1.0f), 0.0f) << "no ocean time";
    EXPECT_EQ(ReadbackWaterVerticalVelocity(earlier, later, -kFrameSeconds, 1.0f), 0.0f)
        << "backward ocean time";
    OceanReadbackPoint analyticEarlier = earlier;
    OceanReadbackPoint analyticLater = later;
    analyticEarlier.Source = OceanQuerySource::AnalyticGerstner;
    analyticLater.Source = OceanQuerySource::AnalyticGerstner;
    EXPECT_EQ(ReadbackWaterVerticalVelocity(analyticEarlier, analyticLater, kFrameSeconds, 1.0f), 0.0f)
        << "not a readback";
    OceanSurfaceSample edgeOn = laterSample;
    edgeOn.NormalWS = Mathematics::Vector3(1.0f, 0.0f, 0.0f);
    EXPECT_EQ(ReadbackWaterVerticalVelocity(earlier, MakeOceanReadbackPoint(edgeOn), kFrameSeconds, 1.0f), 0.0f)
        << "a slope that is not finite";
}

namespace
{
// One Update of a batch's readback history with readback-shaped HalfMeterWave samples at the
// points at the ocean time; returns the vertical water velocity of each point.
std::vector<float32> UpdateHalfMeterWaveReadbacks(OceanReadbackHistory& history, OceanParamsGPU params,
                                                  float32 oceanTime,
                                                  const std::vector<Mathematics::WorldPosition>& points)
{
    params.Time = oceanTime;
    std::vector<OceanSurfaceSample> surface;
    for (const Mathematics::WorldPosition& point : points)
        surface.push_back(HalfMeterWaveReadback(params, static_cast<float32>(point.X), static_cast<float32>(point.Z)));
    const std::vector<Mathematics::Vector3> waveFactors(points.size(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    FillWaterVelocities(surface, waveFactors, points, params, 1.0f, history);
    std::vector<float32> velocities;
    for (const OceanSurfaceSample& sample : surface)
        velocities.push_back(sample.VelocityWS.y);
    return velocities;
}
} // namespace

// A batch's readback history gives no velocity on its first Update, the slope-corrected vertical
// velocity on the next, and none without forward ocean time or with another point count. A steady
// Update keeps the history's storage.
TEST(OceanQueryTests, ReadbackHistoryGivesTheVerticalVelocityAgainstTheLastUpdate)
{
    constexpr float32 kVelocityTolerance = 1e-3f;
    constexpr float32 kSmallestWaterVelocity = 0.1f;
    constexpr float32 kStartTime = 1.0f;
    const OceanParamsGPU params = HalfMeterWave();
    const Mathematics::WorldPosition start{3.0, 0.0, 2.0};
    const Mathematics::WorldPosition moved{start.X + kFrameSeconds * kPushSpeed, 0.0, start.Z};
    OceanReadbackHistory history;

    EXPECT_EQ(UpdateHalfMeterWaveReadbacks(history, params, kStartTime, {start})[0], 0.0f) << "first Update";
    const OceanReadbackPoint* storage = history.Points.data();
    const float32 nextTime = kStartTime + kFrameSeconds;
    const float32 velocity = UpdateHalfMeterWaveReadbacks(history, params, nextTime, {moved})[0];
    const double middleX = 0.5 * (start.X + moved.X);
    const double middleTime = static_cast<double>(kStartTime) + 0.5 * kFrameSeconds;
    EXPECT_GT(std::abs(velocity), kSmallestWaterVelocity);
    EXPECT_NEAR(velocity, HalfMeterWaveVelocity(params, middleX, middleTime).y, kVelocityTolerance);
    EXPECT_EQ(history.Points.data(), storage) << "a steady Update reallocated";

    EXPECT_EQ(UpdateHalfMeterWaveReadbacks(history, params, nextTime, {moved})[0], 0.0f) << "no ocean time";
    EXPECT_EQ(UpdateHalfMeterWaveReadbacks(history, params, kStartTime, {moved})[0], 0.0f)
        << "backward ocean time";
    const std::vector<float32> twoPoints = UpdateHalfMeterWaveReadbacks(history, params, nextTime, {moved, start});
    EXPECT_EQ(twoPoints[0], 0.0f) << "another point count";
    EXPECT_EQ(twoPoints[1], 0.0f) << "another point count";
}

// A point that jumps farther than one texel of the readback data in one Update (a teleport, a
// respawn, a slot that another body takes) reads no velocity on that Update and the
// slope-corrected velocity on the next.
TEST(OceanQueryTests, JumpedReadbackPointReadsNoVelocityForOneUpdate)
{
    constexpr float32 kVelocityTolerance = 1e-3f;
    constexpr float32 kSmallestWaterVelocity = 0.1f;
    constexpr float32 kJumpMeters = 50.0f;
    constexpr float32 kStartTime = 1.0f;
    const OceanParamsGPU params = HalfMeterWave();
    const Mathematics::WorldPosition start{3.0, 0.0, 2.0};
    const Mathematics::WorldPosition jumped{start.X + kJumpMeters, 0.0, start.Z};
    const Mathematics::WorldPosition moved{jumped.X + kFrameSeconds * kPushSpeed, 0.0, jumped.Z};
    OceanReadbackHistory history;
    UpdateHalfMeterWaveReadbacks(history, params, kStartTime, {start});

    EXPECT_EQ(UpdateHalfMeterWaveReadbacks(history, params, kStartTime + kFrameSeconds, {jumped})[0], 0.0f);
    const float32 nextTime = kStartTime + 2.0f * kFrameSeconds;
    const float32 velocity = UpdateHalfMeterWaveReadbacks(history, params, nextTime, {moved})[0];
    const double middleX = 0.5 * (jumped.X + moved.X);
    const double middleTime = static_cast<double>(nextTime) - 0.5 * kFrameSeconds;
    EXPECT_GT(std::abs(velocity), kSmallestWaterVelocity);
    EXPECT_NEAR(velocity, HalfMeterWaveVelocity(params, middleX, middleTime).y, kVelocityTolerance);
}

// Two points that trade places in a batch do not read each other's history.
TEST(OceanQueryTests, ReorderedReadbackPointsDoNotReadEachOthersHistory)
{
    constexpr float32 kStartTime = 1.0f;
    const OceanParamsGPU params = HalfMeterWave();
    const Mathematics::WorldPosition first{3.0, 0.0, 2.0};
    const Mathematics::WorldPosition second{33.0, 0.0, 2.0};
    const float32 step = kFrameSeconds * kPushSpeed;
    OceanReadbackHistory history;
    UpdateHalfMeterWaveReadbacks(history, params, kStartTime, {first, second});

    const std::vector<float32> velocities = UpdateHalfMeterWaveReadbacks(
        history, params, kStartTime + kFrameSeconds,
        {{second.X + step, 0.0, second.Z}, {first.X + step, 0.0, first.Z}});
    EXPECT_EQ(velocities[0], 0.0f);
    EXPECT_EQ(velocities[1], 0.0f);
}

TEST(OceanQueryTests, CollisionProviderRejectsCapacityAndMismatchedBake)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(OceanParamsGPU{});
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    provider.SetMaxQueryPoints(1u);
    Mathematics::WorldPosition points[2]{};
    OceanCollisionQueryDesc query{};
    query.Owner = 1u;
    query.Points = points;
    query.Count = 2u;
    EXPECT_EQ(provider.Submit(query), 0u);

    OceanFFTCollisionAssetDesc desc{};
    desc.Resolution = 2u;
    desc.FrameCount = 2u;
    desc.TimeResolution = 0.5f;
    desc.LoopPeriod = 1.0f;
    desc.LoopLength = 2.0f;
    desc.SmallestWavelength = 1.0f;
    desc.SpatialResolution = 1.0f;
    desc.SpectrumHash = 123u;
    auto asset = std::make_shared<OceanFFTCollisionAsset>();
    ASSERT_TRUE(asset->Reset(desc, std::vector<OceanFFTDisplacementSample>(8u)));
    provider.SetMaxQueryPoints(4u);
    provider.SetBakedFFTAsset(asset);
    provider.SetExpectedSpectrumHash(456u);
    provider.SetMode(OceanCollisionProviderMode::BakedFFTCPU);
    query.Count = 1u;
    const auto handle = provider.Submit(query);
    provider.Update();
    EXPECT_EQ(provider.GetStatus(handle), OceanQueryStatus::AssetMismatch);
}

TEST(OceanQueryTests, ArbitraryGPUQueryQueuesWorldPointsAndSpatialLengths)
{
    OceanGPUQuery query;
    Mathematics::WorldPosition points[2]{};
    points[0] = {12.0, 0.0, -8.0};
    points[1] = {-4000.0, 0.0, 9200.0};
    const OceanGPUQueryToken token = query.Enqueue(points, 2u, 0.5f);
    ASSERT_NE(token, 0u);
    EXPECT_TRUE(query.HasPending());
    OceanParamsGPU ocean{};
    ocean.SeaLevel = 7.0f;
    ocean.FFTCascadeCount = 8u;
    ocean.Time = 3.0f;
    ASSERT_TRUE(query.PrepareNext(ocean, OceanCascadeLayoutGPU{}, OceanAnchor{}, false));
    OceanGPUQueryParamsGPU params{};
    query.FillParams(params);
    EXPECT_EQ(params.PointCount, 2u);
    EXPECT_EQ(params.FFTCascadeCount, 8u);
    EXPECT_FLOAT_EQ(params.SeaLevel, 7.0f);
    EXPECT_FLOAT_EQ(params.MinimumSpatialLength, 0.5f);
    // The first point is in sector 0, the reference sector of the request.
    EXPECT_FLOAT_EQ(params.Points[0][0], 12.0f);
    EXPECT_FLOAT_EQ(params.Points[0][1], -8.0f);
    EXPECT_FLOAT_EQ(params.Points[0][2], 0.0f);
    EXPECT_FLOAT_EQ(params.Points[0][3], 0.0f);
    // The second is in sector (-4, 9): -4,096 m + 96 m and 9,216 m - 16 m.
    EXPECT_FLOAT_EQ(params.Points[1][0], 96.0f);
    EXPECT_FLOAT_EQ(params.Points[1][1], -16.0f);
    EXPECT_FLOAT_EQ(params.Points[1][2], -4.0f);
    EXPECT_FLOAT_EQ(params.Points[1][3], 9.0f);
    EXPECT_FALSE(query.HasPending());
}

TEST(OceanQueryTests, OceanRayTracerFindsFirstSurfaceCrossing)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    OceanParamsGPU params{};
    params.SeaLevel = 2.0f;
    feature.SetParams(params);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    provider.SetMode(OceanCollisionProviderMode::AnalyticGerstner);
    OceanRayTracer tracer(provider);
    OceanRayTraceDesc ray{};
    ray.Owner = 99u;
    ray.Origin.Y = 7.0;
    ray.Direction[1] = -1.0f;
    ray.MaximumDistance = 10.0f;
    ray.SampleCount = 16u;
    const auto handle = tracer.Submit(ray);
    ASSERT_NE(handle, 0u);
    provider.Update();
    OceanRayTraceResult result{};
    ASSERT_TRUE(tracer.TryResolve(handle, result));
    EXPECT_TRUE(result.Hit);
    EXPECT_NEAR(result.Distance, 5.0f, 1e-4f);
    EXPECT_NEAR(result.PositionWS.Y, 2.0, 1e-4);
}

TEST(OceanQueryTests, TypedInputSortAndBlendAreDeterministic)
{
    const ECS::EntityHandle first(1, 1), second(2, 1), fourth(4, 1), eighth(8, 1);
    std::vector<OceanInputDrawPacket> packets(4);
    packets[0].Priority = 2; packets[0].Entity = eighth;
    packets[1].Priority = -1; packets[1].Entity = fourth;
    packets[2].Priority = 2; packets[2].Entity = second;
    packets[3].Priority = -1; packets[3].Entity = first;
    OceanInputDrawRegistry::Sort(packets);
    EXPECT_EQ(packets[0].Entity, first);
    EXPECT_EQ(packets[1].Entity, fourth);
    EXPECT_EQ(packets[2].Entity, second);
    EXPECT_EQ(packets[3].Entity, eighth);
    EXPECT_FLOAT_EQ(OceanInputDrawRegistry::ApplyBlend(
                        2.0f, 3.0f, 1.0f, OceanInputBlendMode::Additive), 5.0f);
    EXPECT_FLOAT_EQ(OceanInputDrawRegistry::ApplyBlend(
                        2.0f, 3.0f, 1.0f, OceanInputBlendMode::Multiply), 6.0f);
    EXPECT_FLOAT_EQ(OceanInputDrawRegistry::ApplyBlend(
                        2.0f, 3.0f, 0.5f, OceanInputBlendMode::Replace), 2.5f);
}

TEST(OceanQueryTests, WaterMaterialsSortByPriorityThenEntityHandle)
{
    // 7:1 sorts before 5:2: the version is the high part of the handle, so handle order is not index order.
    const ECS::EntityHandle laterHandle(5, 2), earlierHandle(7, 1), lowPriority(9, 1);
    const std::vector<ECS::EntityHandle> owners = {laterHandle, earlierHandle, lowPriority, earlierHandle};
    std::vector<OceanWaterMaterialGPU> materials(owners.size());
    for (uint32 i = 0; i < materials.size(); ++i)
    {
        materials[i].EntityIndex = owners[i].Index;
        materials[i].Priority = owners[i] == lowPriority ? 0 : 1;
        materials[i].PointCount = static_cast<float>(i);
    }
    std::vector<uint32> order;
    SortOceanWaterMaterials(materials, owners, order);
    // Pins priority first, then the handle. The two materials of one entity also stay in their given
    // order, but a sort this short keeps equal elements in order anyway, so that tie-break is not pinned.
    const float expected[] = {2.0f, 1.0f, 3.0f, 0.0f};
    for (uint32 i = 0; i < materials.size(); ++i)
        EXPECT_EQ(materials[i].PointCount, expected[i]) << "position " << i;
}

// ApplyBlendRate is the rate of ApplyBlend against its current value, for every blend mode,
// on both sides of the value for Minimum and Maximum.
TEST(OceanQueryTests, BlendRateIsTheRateOfTheBlendAgainstTheCurrentValue)
{
    constexpr float32 kStep = 1e-2f;
    constexpr float32 kRateTolerance = 1e-3f;
    constexpr float32 kValue = 3.0f;
    constexpr float32 kWeight = 0.6f;
    for (const OceanInputBlendMode blend :
         {OceanInputBlendMode::Replace, OceanInputBlendMode::Additive, OceanInputBlendMode::Multiply,
          OceanInputBlendMode::Minimum, OceanInputBlendMode::Maximum})
    {
        for (const float32 current : {2.0f, 4.0f})
        {
            SCOPED_TRACE(testing::Message() << static_cast<uint32>(blend) << " at " << current);
            const float32 difference =
                (OceanInputDrawRegistry::ApplyBlend(current + kStep, kValue, kWeight, blend) -
                 OceanInputDrawRegistry::ApplyBlend(current - kStep, kValue, kWeight, blend)) /
                (2.0f * kStep);
            EXPECT_NEAR(OceanInputDrawRegistry::ApplyBlendRate(current, kValue, kWeight, blend), difference,
                        kRateTolerance);
        }
    }
}

TEST(OceanQueryTests, TimeProvidersCoverPauseNetworkAndTimeline)
{
    OceanCustomTimeProvider custom;
    custom.SetScale(0.5f);
    custom.SetOffset(3.0f);
    OceanTimeSample sample = custom.Sample(10.0f, 2.0f);
    EXPECT_FLOAT_EQ(sample.Time, 8.0f);
    EXPECT_FLOAT_EQ(sample.DeltaTime, 1.0f);
    custom.SetFixedTime(true, 12.0f);
    sample = custom.Sample(20.0f, 1.0f);
    EXPECT_TRUE(sample.Paused);
    EXPECT_FLOAT_EQ(sample.Time, 12.0f);
    EXPECT_FLOAT_EQ(sample.DeltaTime, 0.0f);

    OceanNetworkOffsetTimeProvider network;
    network.SetNetworkOffset(5.0f);
    network.SetRate(2.0f);
    sample = network.Sample(4.0f, 0.5f);
    EXPECT_FLOAT_EQ(sample.Time, 13.0f);
    EXPECT_FLOAT_EQ(sample.DeltaTime, 1.0f);

    OceanTimelineTimeProvider timeline;
    timeline.SetTimelineTime(7.0f, true, 0.5f);
    sample = timeline.Sample(100.0f, 2.0f);
    EXPECT_FLOAT_EQ(sample.Time, 7.0f);
    EXPECT_FLOAT_EQ(sample.DeltaTime, 1.0f);
    sample = timeline.Sample(100.0f, 2.0f);
    EXPECT_FLOAT_EQ(sample.Time, 8.0f);
}

TEST(OceanQueryTests, OceanSettingsAssetRoundTripsAndAssetTypesAreRegistered)
{
    OceanSettingsAsset settings;
    settings.Kind = OceanSettingsKind::DynamicWaves;
    settings.DynamicWaves.SimulationFrequency = 90.0f;
    settings.DynamicWaves.MaximumSubsteps = 6u;
    settings.DynamicWaves.CourantNumber = 0.6f;
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "GameEngine_OceanSettings_Test.oceansettings";
    std::filesystem::remove(path);
    ASSERT_TRUE(settings.SaveJson(path));
    OceanSettings asset(GUID::Generate(), path);
    ASSERT_TRUE(asset.Load());
    const OceanSettingsAsset& loaded = *asset.GetData();
    EXPECT_EQ(loaded.Kind, OceanSettingsKind::DynamicWaves);
    EXPECT_FLOAT_EQ(loaded.DynamicWaves.SimulationFrequency, 90.0f);
    EXPECT_EQ(loaded.DynamicWaves.MaximumSubsteps, 6u);
    std::filesystem::remove(path);

    EXPECT_EQ(GetAssetTypeFromExtension(".oceanfft"), AssetType::OceanFFTCollision);
    EXPECT_EQ(GetAssetTypeFromExtension(".oceansettings"), AssetType::OceanSettings);
    EXPECT_EQ(GetAssetTypeFromExtension(".oceanpreset"), AssetType::OceanPreset);
    EXPECT_TRUE(IsBinaryAssetType(AssetType::OceanFFTCollision));
    EXPECT_TRUE(IsTextBasedAssetType(AssetType::OceanSettings));
    EXPECT_TRUE(IsTextBasedAssetType(AssetType::OceanPreset));
}

// A settings save puts a new file in place of the old one and never writes into it, so a save that fails keeps the
// old settings whole: a hard link to the old file keeps its bytes. The file takes the LF line ends of the text assets.
TEST(OceanQueryTests, OceanSettingsSaveReplacesTheFileAndDoesNotWriteIntoIt)
{
    const std::filesystem::path folder =
        std::filesystem::temp_directory_path() / ("ocean-settings-replace-" + GUID::Generate().ToString());
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Sea.oceansettings";
    std::ofstream(path, std::ios::binary) << "old settings";
    std::filesystem::create_hard_link(path, folder / "Sea.link");

    ASSERT_TRUE(OceanSettingsAsset{}.SaveJson(path));

    std::string linked;
    ASSERT_TRUE(ReadFileTextShared(folder / "Sea.link", linked));
    EXPECT_EQ(linked, "old settings");
    std::string text;
    ASSERT_TRUE(ReadFileTextShared(path, text));
    EXPECT_EQ(text.find('\r'), std::string::npos);
    OceanSettings asset(GUID::Generate(), path);
    EXPECT_TRUE(asset.Load());
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
}

TEST(OceanQueryTests, OceanPresetAppliesLiveBaseAndSparseOverrides)
{
    auto preset = std::make_shared<OceanPresetAsset>();
    preset->Set("Renderer.LodCount", uint64{3u});
    preset->Set("Renderer.GravityMultiplier", 0.75);

    Components::OceanRenderer renderer{};
    renderer.LodCount = 9u;
    const Components::OceanPresetOverride overrides[] = {{HashStringId("Renderer.LodCount")}};
    const auto typeId = ECS::GetComponentTypeId<Components::OceanRenderer>();
    EXPECT_EQ(preset->Apply("Renderer", typeId, &renderer, sizeof(renderer), overrides), 1u);
    EXPECT_EQ(renderer.LodCount, 9u);
    EXPECT_FLOAT_EQ(renderer.GravityMultiplier, 0.75f);

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() / "GameEngine_OceanPreset_Test.oceanpreset";
    std::filesystem::remove(path);
    ASSERT_TRUE(preset->SaveJson(path));
    OceanPreset asset(GUID::Generate(), path);
    ASSERT_TRUE(asset.Load());
    const OceanPresetAsset& loaded = *asset.GetData();
    EXPECT_NE(loaded.Find("Renderer.GravityMultiplier"), nullptr);
    Components::OceanRenderer loadedRenderer{};
    loadedRenderer.LodCount = 9u;
    EXPECT_EQ(loaded.Apply("Renderer", typeId, &loadedRenderer, sizeof(loadedRenderer), overrides), 1u);
    EXPECT_EQ(loadedRenderer.LodCount, 9u);
    std::filesystem::remove(path);
}

TEST(OceanQueryTests, ContinuousRibbonCoversLongSegmentsWithoutStampBudgets)
{
    OceanRibbonStyle style{};
    style.Width = 2;
    style.FlowSpeed = 3;
    style.Depth = 4;
    style.Flags = 1u | 2u | 4u | 16u | 32u;
    style.UnderwaterDepth = 10;
    const std::vector<OceanRibbonPoint> points = {{0, 1, 0, 1, 0}, {1000, 1, 0, 1, 0}};
    OceanSplineRaster ribbon;
    ribbon.SetTriangles(BuildOceanRibbon(points, style));
    ASSERT_EQ(ribbon.GetTriangleCount(), 2u);
    EXPECT_TRUE(ribbon.Contains(500, 0));
    EXPECT_FALSE(ribbon.Contains(500, 2.1f));
    EXPECT_FALSE(ribbon.Contains(-1, 0));
    OceanCurrentSample flow{};
    ribbon.ApplyFlow(500, 0, flow); // shared diagonal must contribute only once
    EXPECT_TRUE(flow.Valid);
    EXPECT_FLOAT_EQ(flow.FlowX, 3);
    EXPECT_FLOAT_EQ(flow.FlowZ, 0);
    float depth = 0;
    EXPECT_TRUE(ribbon.SampleDepth(500, 0, depth));
    EXPECT_FLOAT_EQ(depth, 4);
    EXPECT_TRUE(ribbon.UnderwaterDepth(500, -2, 0, depth));
    EXPECT_FLOAT_EQ(depth, 3);
    EXPECT_FALSE(ribbon.UnderwaterDepth(500, -20, 0, depth));
    ribbon.SetTriangles({});
    EXPECT_FALSE(ribbon.Contains(500, 0));
    EXPECT_FALSE(ribbon.HasField(1));
}

// The cascade bakes a ribbon draws into rerun only on a reported change, so an
// unchanged spline must not report one frame after frame.
TEST(OceanQueryTests, RibbonReportsATriangleChangeOnlyWhenTheTrianglesChange)
{
    OceanRibbonStyle style{};
    style.Width = 2;
    style.Flags = 2u | 16u;
    const auto triangles = BuildOceanRibbon({{0, 0, 0, 1, 0}, {10, 0, 0, 1, 0}}, style);
    OceanSplineRaster ribbon;
    EXPECT_TRUE(ribbon.SetTriangles(triangles));
    EXPECT_FALSE(ribbon.SetTriangles(triangles));
    style.Width = 3;
    EXPECT_TRUE(ribbon.SetTriangles(BuildOceanRibbon({{0, 0, 0, 1, 0}, {10, 0, 0, 1, 0}}, style)));
    EXPECT_TRUE(ribbon.SetTriangles({}));
    EXPECT_FALSE(ribbon.SetTriangles({}));
}

TEST(OceanQueryTests, RibbonJoinsStayContinuousAndDifferentCurrentsAccumulate)
{
    OceanRibbonStyle style{};
    style.Width = 2;
    style.FlowSpeed = 3;
    style.Flags = 2u | 16u;
    const std::vector<OceanRibbonPoint> points = {
        {0, 0, 0, 1, 0}, {10, 0, 0, 0.7071f, 0.7071f}, {10, 0, 10, 0, 1}};
    auto triangles = BuildOceanRibbon(points, style);
    OceanSplineRaster ribbon;
    ribbon.SetTriangles(triangles);
    EXPECT_TRUE(ribbon.Contains(9.5f, 0.5f));
    EXPECT_TRUE(ribbon.Contains(10, 5));
    style.Id = 1;
    style.FlowSpeed = 2;
    auto second = BuildOceanRibbon({{0, 0, 0, 1, 0}, {10, 0, 0, 1, 0}}, style);
    triangles.insert(triangles.end(), second.begin(), second.end());
    ribbon.SetTriangles(triangles);
    OceanCurrentSample flow{};
    ribbon.ApplyFlow(1, 0, flow);
    EXPECT_GT(flow.FlowX, 4.8f);
    EXPECT_LT(flow.FlowX, 5.1f);
}

// The triangles reach past the true edge so the clip and paint ramps can
// straddle it; every CPU query still ends at the true edge.
TEST(OceanQueryTests, RibbonApronCarriesTheEdgeRampButQueriesEndAtTheTrueEdge)
{
    OceanRibbonStyle style{};
    style.Width = 2;
    style.FlowSpeed = 3;
    style.Depth = 4;
    style.UnderwaterDepth = 10;
    style.Flags = 1u | 2u | 4u | 16u | 32u;
    const auto triangles = BuildOceanRibbon({{0, 0, 0, 1, 0}, {10, 0, 0, 1, 0}}, style);
    ASSERT_EQ(triangles.size(), 2u);
    float reach = 0;
    for (const auto &t : triangles)
        for (const float *v : {t.A.v, t.B.v, t.C.v})
            reach = std::max(reach, std::abs(v[1]));
    EXPECT_FLOAT_EQ(reach, 4.0f) << "the apron is one half-width by default";
    Mathematics::Vector3 bary;
    ASSERT_TRUE(SampleOceanRibbonTriangle(triangles[0], 5, -3, bary) ||
                SampleOceanRibbonTriangle(triangles[1], 5, -3, bary));
    OceanSplineRaster ribbon;
    ribbon.SetTriangles(triangles);
    EXPECT_TRUE(ribbon.Contains(5, 1.9f));
    EXPECT_FALSE(ribbon.Contains(5, 2.1f));
    EXPECT_FALSE(ribbon.Contains(5, -3.5f));
    float depth = 0;
    EXPECT_FALSE(ribbon.SampleDepth(5, 2.5f, depth));
    EXPECT_FALSE(ribbon.UnderwaterDepth(5, -1, -2.5f, depth));
    OceanCurrentSample flow{};
    ribbon.ApplyFlow(5, 3, flow);
    EXPECT_FALSE(flow.Valid);

    style.Feather = 10;
    const auto feathered = BuildOceanRibbon({{0, 0, 0, 1, 0}, {10, 0, 0, 1, 0}}, style);
    reach = 0;
    for (const auto &t : feathered)
        for (const float *v : {t.A.v, t.B.v, t.C.v})
            reach = std::max(reach, std::abs(v[1]));
    EXPECT_FLOAT_EQ(reach, 7.0f) << "a wide feather widens the apron to half the feather";
}

TEST(OceanQueryTests, RibbonDepthFeatherAndUnderwaterHierarchy)
{
    OceanRibbonStyle style{};
    style.Width = 2;
    style.Depth = 4;
    style.DepthFeather = 1;
    style.DepthSaturation = kDepthBandSaturationMeters;
    style.UnderwaterDepth = 10;
    style.Flags = 1u | 32u;
    std::vector<OceanRibbonPoint> points;
    for (uint32 i = 0; i < 100; ++i)
        points.push_back({static_cast<float>(i * 10), 2, 0, 1, 0});
    OceanSplineRaster ribbon;
    ribbon.SetTriangles(BuildOceanRibbon(points, style));
    float depth = 0;
    ASSERT_TRUE(ribbon.SampleDepth(5, 1.5f, depth));
    EXPECT_FLOAT_EQ(depth, (kDepthBandSaturationMeters + 4.0f) * 0.5f);
    std::vector<OceanRibbonTriangleGPU> tree;
    ribbon.CopyUnderwaterTree(tree);
    ASSERT_FALSE(tree.empty());
    EXPECT_EQ(tree[0].Meta[1], tree.size());
    EXPECT_FLOAT_EQ(tree[0].A[1], -8);
    EXPECT_FLOAT_EQ(tree[0].B[1], 2);
    size_t leaves = 0;
    for (size_t i = 0; i < tree.size(); ++i)
    {
        if (tree[i].Meta[0] & 0x80000000u)
        {
            EXPECT_GT(tree[i].Meta[1], i);
            EXPECT_LE(tree[i].Meta[1], tree.size());
        }
        else
            ++leaves;
    }
    EXPECT_EQ(leaves, 198u);
    EXPECT_TRUE(ribbon.UnderwaterDepth(5, 0, 0, depth));
    EXPECT_FLOAT_EQ(depth, 2);
}

TEST(OceanQueryTests, ARefusedWaterTextureKeepsItsFallbackAndTheOtherTexture)
{
    const Components::OceanSurface surface{};
    const auto foam = BuildOceanWaterMaterial(surface, 3u, 0u);
    EXPECT_EQ(foam.FoamTexture, 3u);
    EXPECT_EQ(foam.NormalTexture, ~0u);

    const auto normal = BuildOceanWaterMaterial(surface, 0u, 7u);
    EXPECT_EQ(normal.FoamTexture, ~0u);
    EXPECT_EQ(normal.NormalTexture, 7u);

    const auto neither = BuildOceanWaterMaterial(surface, 0u, 0u);
    EXPECT_EQ(neither.FoamTexture, ~0u);
    EXPECT_EQ(neither.NormalTexture, ~0u);
}

// A water-body preset overrides surface values for its material only, and its
// texture references validate: a bad reference keeps the last good one, an empty
// one clears it.
TEST(OceanQueryTests, WaterMaterialPresetsApplyValuesAndValidateTextureReferences)
{
    Components::OceanSurface surface{};
    surface.Roughness = 0.12f;
    OceanPresetAsset preset;
    preset.Set("Surface.Roughness", 0.7);
    preset.Set("Surface.FoamBubbleCoverage", 0.0);
    const auto type = ECS::GetComponentTypeId<Components::OceanSurface>();
    EXPECT_EQ(preset.Apply("Surface", type, &surface, sizeof(surface), {}), 2u);
    auto material = BuildOceanWaterMaterial(surface);
    EXPECT_FLOAT_EQ(material.Surface[2], 0.7f);
    EXPECT_FLOAT_EQ(material.Bubbles[0], 0);
    EXPECT_FLOAT_EQ(material.FoamDetail[1], surface.FoamScale);
    EXPECT_EQ(material.FoamTexture, ~0u);

    const GUID texture("2a119632-5328-4bfb-b78c-a27b287dbf68");
    OceanPresetAsset textured;
    textured.Set("Surface.FoamTexture", texture.ToString());
    EXPECT_EQ(textured.Apply("Surface", type, &surface, sizeof(surface), {}), 1u);
    EXPECT_EQ(surface.FoamTexture.ToGuid(), texture);
    textured.Set("Surface.FoamTexture", std::string("invalid"));
    EXPECT_EQ(textured.Apply("Surface", type, &surface, sizeof(surface), {}), 0u);
    EXPECT_EQ(surface.FoamTexture.ToGuid(), texture);
    textured.Set("Surface.FoamTexture", std::string());
    EXPECT_EQ(textured.Apply("Surface", type, &surface, sizeof(surface), {}), 1u);
    EXPECT_TRUE(surface.FoamTexture.IsNull());
}

// The shallow clarity window was literals in ocean_surface.glsl (8 m of path,
// floor 0.22). Its defaults on the component and on the GPU block must stay
// those values so every existing scene renders as before.
TEST(OceanQueryTests, ShallowClarityWindowDefaultsKeepTheFormerShaderConstants)
{
    const Components::OceanSurface surface{};
    EXPECT_FLOAT_EQ(surface.ShallowClarityDistance, 8.0f);
    EXPECT_FLOAT_EQ(surface.ShallowClarityFloor, 0.22f);
    const OceanParamsGPU blockDefaults{};
    EXPECT_FLOAT_EQ(blockDefaults.ShallowClarityDistance, 8.0f);
    EXPECT_FLOAT_EQ(blockDefaults.ShallowClarityFloor, 0.22f);

    OceanParamsGPU params{};
    params.ShallowClarityDistance = -1.0f;
    params.ShallowClarityFloor = -1.0f;
    PackShallowClarityWindow(surface, params);
    EXPECT_EQ(params.ShallowClarityDistance, 8.0f);
    EXPECT_EQ(params.ShallowClarityFloor, 0.22f);
}

// The extraction passes authored values through and clamps the ones the shader
// cannot evaluate: a zero distance (an undefined smoothstep) and a floor
// outside [0, 1].
TEST(OceanQueryTests, ShallowClarityWindowPacksAuthoredValuesAndClampsUnusableOnes)
{
    Components::OceanSurface surface{};
    OceanParamsGPU params{};
    surface.ShallowClarityDistance = 2.0f;
    surface.ShallowClarityFloor = 0.05f;
    PackShallowClarityWindow(surface, params);
    EXPECT_FLOAT_EQ(params.ShallowClarityDistance, 2.0f);
    EXPECT_FLOAT_EQ(params.ShallowClarityFloor, 0.05f);

    surface.ShallowClarityDistance = 0.0f;
    surface.ShallowClarityFloor = 1.5f;
    PackShallowClarityWindow(surface, params);
    EXPECT_GT(params.ShallowClarityDistance, 0.0f);
    EXPECT_FLOAT_EQ(params.ShallowClarityFloor, 1.0f);

    surface.ShallowClarityDistance = -3.0f;
    surface.ShallowClarityFloor = -0.5f;
    PackShallowClarityWindow(surface, params);
    EXPECT_GT(params.ShallowClarityDistance, 0.0f);
    EXPECT_FLOAT_EQ(params.ShallowClarityFloor, 0.0f);
}

// Both fields are reflected (so scenes and presets carry them) with inspector
// slider bounds that hold their defaults.
TEST(OceanQueryTests, ShallowClarityWindowFieldsAreReflectedWithSliderRanges)
{
    const auto type = ECS::GetComponentTypeId<Components::OceanSurface>();
    struct Expected
    {
        const char* Field;
        float Min;
        float Max;
        float Default;
    };
    for (const Expected e : {Expected{"ShallowClarityDistance", 0.01f, 50.0f, 8.0f},
                             Expected{"ShallowClarityFloor", 0.0f, 1.0f, 0.22f}})
    {
        SCOPED_TRACE(e.Field);
        const ECS::FieldInfo* field = ECS::ComponentFieldRegistry::FindField(type, e.Field);
        ASSERT_NE(field, nullptr);
        EXPECT_EQ(field->Size, sizeof(float32));
        EXPECT_TRUE(field->HasRange);
        EXPECT_FLOAT_EQ(field->MinValue, e.Min);
        EXPECT_FLOAT_EQ(field->MaxValue, e.Max);
        EXPECT_GE(e.Default, field->MinValue);
        EXPECT_LE(e.Default, field->MaxValue);
    }

    Components::OceanSurface surface{};
    OceanPresetAsset preset;
    preset.Set("Surface.ShallowClarityDistance", 2.5);
    preset.Set("Surface.ShallowClarityFloor", 0.1);
    EXPECT_EQ(preset.Apply("Surface", type, &surface, sizeof(surface), {}), 2u);
    EXPECT_FLOAT_EQ(surface.ShallowClarityDistance, 2.5f);
    EXPECT_FLOAT_EQ(surface.ShallowClarityFloor, 0.1f);
}

// The inspector's tooltip is the field's "@ge-tooltip" marker in the component header,
// carried into the field table by the generated reflection.
TEST(OceanQueryTests, SurfaceAndRendererFieldsCarryTheirHeaderTooltips)
{
    const ECS::FieldInfo* deepColor =
        ECS::ComponentFieldRegistry::FindField(ECS::GetComponentTypeId<Components::OceanSurface>(), "DeepColor");
    ASSERT_NE(deepColor, nullptr);
    EXPECT_EQ(deepColor->Tooltip, "Base deep-water color used when depth fog fully hides the refracted scene.");

    const ECS::FieldInfo* lodCount =
        ECS::ComponentFieldRegistry::FindField(ECS::GetComponentTypeId<Components::OceanRenderer>(), "LodCount");
    ASSERT_NE(lodCount, nullptr);
    EXPECT_EQ(lodCount->Tooltip, "Number of camera-snapped ocean LOD cascade layers.");
}

namespace
{
// CPU mirror of the surface's depth fog over `path` meters of view ray below the surface, seen from above, with every
// falloff (WaterDepthFogShapedDistance, WaterDepthFogAlpha in Water/water_shading.glsl, WaterShallowFogScale in
// Water/water_optics.glsl): the largest fraction of the seabed's color that a channel keeps.
float32 SeabedShownFraction(const OceanParamsGPU& params, float32 path)
{
    const float32 start = std::max(params.DepthFogStartDistance, 0.0f);
    const float32 clear = std::max(path - start, 0.0f);
    const float32 power = std::max(params.DepthFogFalloffPower, 0.01f);
    float32 shaped = std::pow(clear, power);
    if (params.DepthFogFalloffMode >= 0.5f)
    {
        const float32 densest = std::max({params.DepthFogDensity[0], params.DepthFogDensity[1],
                                          params.DepthFogDensity[2], 1.0e-3f});
        const float32 end = params.DepthFogEndDistance > start ? params.DepthFogEndDistance : start + 8.0f / densest;
        const float32 range = std::max(end - start, 1.0e-3f);
        float32 t = Math::Clamp01(clear / range);
        if (params.DepthFogFalloffMode > 1.5f)
            t = t * t * (3.0f - 2.0f * t);
        shaped = std::pow(t, power) * range;
    }
    const float32 window = Math::Clamp01(path / params.ShallowClarityDistance);
    const float32 scale = params.ShallowClarityFloor +
                          (1.0f - params.ShallowClarityFloor) * window * window * (3.0f - 2.0f * window);
    float32 shown = 0.0f;
    for (uint32 channel = 0; channel < 3; ++channel)
        shown = std::max(shown, 1.0f - (1.0f - std::exp(-params.DepthFogDensity[channel] * shaped)) * scale);
    return shown;
}

// A camera at `eyeY` that looks along +Z, pitched down by `pitchDegrees`, with the given vertical field of view and
// aspect ratio.
::GameEngine::Rendering::CameraData SeaCamera(float32 eyeY, float32 fovYDegrees, float32 aspect,
                                              float32 pitchDegrees = 0.0f)
{
    ::GameEngine::Rendering::CameraData camera{};
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(Mathematics::ToRadians(fovYDegrees), aspect, 0.1f,
                                                             1000.0f);
    const float32 pitch = Mathematics::ToRadians(pitchDegrees);
    const Mathematics::Vector3 eye(0.0f, eyeY, 0.0f);
    camera.view = Mathematics::MakeLookAtLH(eye, eye + Mathematics::Vector3(0.0f, -std::sin(pitch), std::cos(pitch)),
                                            Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    Engine::Renderer::SetCameraEye(camera, Mathematics::WorldPosition{0.0, eyeY, 0.0});
    return camera;
}

OceanParamsGPU SeaParams()
{
    OceanParamsGPU params{};
    params.SeaLevel = -15.0f;
    params.DepthFogDensity = {0.42f, 0.1f, 0.1f};
    params.ShallowClarityDistance = 8.0f;
    params.ShallowClarityFloor = 0.22f;
    return params;
}
} // namespace

// The hidden path of each share is the shortest path that lets through at most that share of the seabed's color in
// every channel: a path 1% shorter lets through more, for each falloff and window. The terrain coarsens the seabed
// past the faint share's path and draws none past the hidden share's.
TEST(OceanQueryTests, SeabedHiddenPathIsTheShortestPathThatHidesTheSeabed)
{
    struct Case
    {
        const char* Name;
        ColorLinear Density;
        float32 Mode, Start, End, Power, Distance, Floor;
    };
    const Case cases[] = {
        {"component defaults", {0.9f, 0.3f, 0.35f}, 0.0f, 0.0f, 0.0f, 1.0f, 8.0f, 0.22f},
        {"clear water", {0.42f, 0.1f, 0.1f}, 0.0f, 0.0f, 0.0f, 1.0f, 8.0f, 0.22f},
        {"exponential, start and power", {0.42f, 0.1f, 0.1f}, 0.0f, 3.0f, 0.0f, 1.5f, 8.0f, 0.22f},
        {"linear, end 40 m", {0.9f, 0.3f, 0.35f}, 1.0f, 0.0f, 40.0f, 1.0f, 8.0f, 0.22f},
        {"smooth, end 80 m", {1.6f, 0.9f, 0.6f}, 2.0f, 0.0f, 80.0f, 1.0f, 8.0f, 0.22f},
        {"long clarity window", {1.6f, 0.9f, 0.6f}, 0.0f, 0.0f, 0.0f, 1.0f, 50.0f, 0.0f},
        {"clarity window off", {1.6f, 0.9f, 0.6f}, 0.0f, 0.0f, 0.0f, 1.0f, 50.0f, 1.0f},
    };
    for (const Case& c : cases)
        for (const float32 share : {kOceanSeabedFaintTransmittance, OceanSeabedHiddenTransmittance(OceanParamsGPU{})})
        {
            SCOPED_TRACE(std::string(c.Name) + ", share " + std::to_string(share));
            OceanParamsGPU params{};
            params.DepthFogDensity = {c.Density.r, c.Density.g, c.Density.b};
            params.DepthFogFalloffMode = c.Mode;
            params.DepthFogStartDistance = c.Start;
            params.DepthFogEndDistance = c.End;
            params.DepthFogFalloffPower = c.Power;
            params.ShallowClarityDistance = c.Distance;
            params.ShallowClarityFloor = c.Floor;
            const float32 path = OceanSeabedHiddenPathM(params, share);
            ASSERT_TRUE(std::isfinite(path));
            EXPECT_LE(SeabedShownFraction(params, path), share + 1e-6f) << path << " m";
            EXPECT_GT(SeabedShownFraction(params, path * 0.99f), share) << path << " m";
        }
}

// A fog that never gets to the share (a linear falloff that ends first, a channel with no density) gives no path, so
// the terrain keeps the whole seabed.
TEST(OceanQueryTests, SeabedHiddenPathIsInfiniteWhereTheFogNeverHidesTheSeabed)
{
    OceanParamsGPU params{};
    params.DepthFogDensity = {0.9f, 0.3f, 0.35f};
    params.DepthFogFalloffMode = 1.0f;
    params.DepthFogEndDistance = 10.0f; // 0.3 x 10 m: a fog of at most 95%
    EXPECT_TRUE(std::isinf(OceanSeabedHiddenPathM(params, OceanSeabedHiddenTransmittance(params))));
    EXPECT_TRUE(std::isinf(OceanSeabedHiddenPathM(params, kOceanSeabedFaintTransmittance)));

    params.DepthFogFalloffMode = 0.0f;
    params.DepthFogDensity = {0.9f, 0.0f, 0.35f};
    EXPECT_TRUE(std::isinf(OceanSeabedHiddenPathM(params, OceanSeabedHiddenTransmittance(params))));
}

// Past the cut-off share, the brightest bed under the brightest caustics moves the darkest water body's display
// code by less than one step of the steepest tone curve, and by no less than half of one (no needless cut-off).
TEST(OceanQueryTests, SeabedHiddenShareKeepsTheBrightestCausticBedUnderOneDisplayCode)
{
    for (const float32 strength : {0.0f, 3.2f, 8.0f, -2.0f})
    {
        SCOPED_TRACE(strength);
        OceanParamsGPU params{};
        params.CausticsStrength = strength;
        // OceanCaustics in Ocean/ocean_common.glsl at its brightest (a x b at 1, or at 0 for a negative strength).
        const float32 caustics = std::max({1.0f, 1.0f + (1.0f - params.CausticsAverage) * strength,
                                           1.0f - params.CausticsAverage * strength});
        const float32 codes = OceanSeabedHiddenTransmittance(params) * kOceanSeabedExposedLuminanceBound * caustics *
                              kOceanSteepestDisplayCodesPerLuminance;
        EXPECT_LE(codes, 1.0f);
        EXPECT_GE(codes, 0.5f);
    }
}

// A floor that moves restarts the terrain update. A measured wave bound that crosses a whole meter every 2 s moves
// the held floor once over a minute at 100 Hz: it falls at once and rises only one to two holds after the high bound.
TEST(OceanQueryTests, SeabedFloorFallsAtOnceAndRisesOnlyAfterTheHold)
{
    using namespace std::chrono_literals;
    const OceanRecentMaximum::Clock::time_point t0{};
    OceanRecentMaximum hold(kOceanSeabedFloorHold);
    float32 held = OceanSeabedHeldWaveBound(hold, 4.8f, t0);
    EXPECT_EQ(held, 5.0f);
    uint32 moves = 0;
    for (auto t = 10ms; t < 60s; t += 10ms)
    {
        const float32 waveBound = (t / 2s) % 2 == 1 ? 5.2f : 4.8f;
        const float32 next = OceanSeabedHeldWaveBound(hold, waveBound, t0 + t);
        if (t == 2s)
            EXPECT_EQ(next, 6.0f) << "the floor falls with the first high bound";
        moves += next != held ? 1u : 0u;
        held = next;
    }
    EXPECT_EQ(moves, 1u);
    const auto lastHigh = t0 + 60s - 10ms;
    EXPECT_EQ(OceanSeabedHeldWaveBound(hold, 4.8f, lastHigh + kOceanSeabedFloorHold - 10ms), 6.0f);
    EXPECT_EQ(OceanSeabedHeldWaveBound(hold, 4.8f, lastHigh + 2 * kOceanSeabedFloorHold + 10ms), 5.0f);
}

// The cover of a camera over the sea by numbers. The floor is the sea level less the wave bound rounded up to whole
// meters, and the paths are the hidden paths. The refraction read moves up to 0.05 x RefractionStrength in each screen
// UV axis: 2 NDC units of it turn a ray by up.y x tan(fovY / 2) of drop a meter of eye depth, and right.y = 0.
TEST(OceanQueryTests, SeabedCoverOfACameraAboveTheWavesHoldsTheHiddenPathsAndTheRefractionReach)
{
    OceanParamsGPU params = SeaParams();
    params.RefractionStrength = 0.8f;
    constexpr float32 kTanY = 0.57735027f; // 60 degrees vertical
    constexpr float32 kAspect = 3.0f;

    const OceanSeabedCover level = OceanSeabedCoverOfCamera(params, 1.4f, 1.4f, 0.1f, SeaCamera(1.9f, 60.0f, kAspect));
    EXPECT_EQ(level.SurfaceFloorY, -17.0f);
    EXPECT_FLOAT_EQ(level.HiddenPathM, OceanSeabedHiddenPathM(params, OceanSeabedHiddenTransmittance(params)));
    EXPECT_FLOAT_EQ(level.FaintPathM, OceanSeabedHiddenPathM(params, kOceanSeabedFaintTransmittance));
    EXPECT_LT(level.FaintPathM, level.HiddenPathM);
    EXPECT_NEAR(level.RefractionReach, 2.0f * 0.05f * 0.8f * kTanY, 1e-5f);

    const OceanSeabedCover pitched =
        OceanSeabedCoverOfCamera(params, 1.4f, 1.4f, 0.1f, SeaCamera(1.9f, 60.0f, kAspect, 30.0f));
    EXPECT_NEAR(pitched.RefractionReach, 2.0f * 0.05f * 0.8f * kTanY * 0.8660254f, 1e-5f);
}

// High waves lower the floor that the rule measures from, so the same seabed lies nearer the surface; a camera whose
// near plane a crest under it can reach, under the water or in a trough gets no cover; an orthographic camera gets
// none.
TEST(OceanQueryTests, SeabedCoverFollowsTheWavesAndTheSideOfTheSurfaceTheCameraIsOn)
{
    const OceanParamsGPU params = SeaParams();
    const OceanSeabedCover calm = OceanSeabedCoverOfCamera(params, 0.25f, 0.25f, 0.1f, SeaCamera(30.0f, 60.0f, 1.0f));
    const OceanSeabedCover high = OceanSeabedCoverOfCamera(params, 9.5f, 9.5f, 0.1f, SeaCamera(30.0f, 60.0f, 1.0f));
    EXPECT_EQ(calm.SurfaceFloorY, -16.0f);
    EXPECT_EQ(high.SurfaceFloorY, -25.0f);
    EXPECT_EQ(high.HiddenPathM, calm.HiddenPathM);

    // The lowest eye that keeps the cover: the crest under the eye and the surface cull clearance. A calm sea under
    // the eye lets a lower eye keep it under the same wave bound.
    for (const float32 eyeCrest : {9.5f, 0.5f})
    {
        SCOPED_TRACE(eyeCrest);
        const float32 lowestEye = params.SeaLevel + eyeCrest + OceanRenderFeature::kSurfaceCullClearance;
        const OceanSeabedCover lowest = OceanSeabedCoverOfCamera(params, 9.5f, eyeCrest, 0.0f,
                                                                 SeaCamera(lowestEye, 60.0f, 1.0f));
        EXPECT_GT(lowest.HiddenPathM, 0.0f);
        EXPECT_EQ(lowest.SurfaceFloorY, -25.0f);
        for (const float32 eyeY : {lowestEye - 0.5f, params.SeaLevel, params.SeaLevel - 5.0f})
        {
            SCOPED_TRACE(eyeY);
            const OceanSeabedCover none =
                OceanSeabedCoverOfCamera(params, 9.5f, eyeCrest, 0.0f, SeaCamera(eyeY, 60.0f, 1.0f));
            EXPECT_EQ(none.HiddenPathM, 0.0f);
            EXPECT_EQ(none.FaintPathM, 0.0f);
        }
    }

    // The lowest ray starts at the near plane's lower corners: 10 m ahead of a level eye they lie 10 x tan 30 deg
    // = 5.8 m under it, so that eye needs as much more height over the crest.
    const float32 eyeY = params.SeaLevel + 0.5f + OceanRenderFeature::kSurfaceCullClearance + 1.0f;
    EXPECT_GT(OceanSeabedCoverOfCamera(params, 9.5f, 0.5f, 0.1f, SeaCamera(eyeY, 60.0f, 1.0f)).HiddenPathM, 0.0f);
    EXPECT_EQ(OceanSeabedCoverOfCamera(params, 9.5f, 0.5f, 10.0f, SeaCamera(eyeY, 60.0f, 1.0f)).HiddenPathM, 0.0f);
    EXPECT_GT(OceanSeabedCoverOfCamera(params, 9.5f, 0.5f, 10.0f, SeaCamera(eyeY + 5.0f, 60.0f, 1.0f)).HiddenPathM,
              0.0f);

    ::GameEngine::Rendering::CameraData orthographic = SeaCamera(30.0f, 60.0f, 1.0f);
    orthographic.proj = Mathematics::MakeOrthographicLH_ZO_ReverseZ(-50.0f, 50.0f, -50.0f, 50.0f, 0.1f, 1000.0f);
    EXPECT_EQ(OceanSeabedCoverOfCamera(params, 0.25f, 0.25f, 0.1f, orthographic).HiddenPathM, 0.0f);
}

// A non-finite authored value (a scene or preset edited by hand) would reach the shader's
// smoothstep as NaN; the extraction falls back to that field's default instead, and leaves the
// other field's authored value alone.
TEST(OceanQueryTests, ShallowClarityWindowFallsBackToTheDefaultsForNonFiniteValues)
{
    const Components::OceanSurface defaults{};
    for (const float32 bad : {std::numeric_limits<float32>::quiet_NaN(),
                              std::numeric_limits<float32>::infinity(),
                              -std::numeric_limits<float32>::infinity()})
    {
        SCOPED_TRACE(bad);
        Components::OceanSurface surface{};
        surface.ShallowClarityDistance = bad;
        surface.ShallowClarityFloor = bad;
        OceanParamsGPU params{};
        params.ShallowClarityDistance = -1.0f;
        params.ShallowClarityFloor = -1.0f;
        PackShallowClarityWindow(surface, params);
        EXPECT_EQ(params.ShallowClarityDistance, defaults.ShallowClarityDistance);
        EXPECT_EQ(params.ShallowClarityFloor, defaults.ShallowClarityFloor);

        surface.ShallowClarityDistance = 3.0f;
        surface.ShallowClarityFloor = bad;
        PackShallowClarityWindow(surface, params);
        EXPECT_EQ(params.ShallowClarityDistance, 3.0f);
        EXPECT_EQ(params.ShallowClarityFloor, defaults.ShallowClarityFloor);

        surface.ShallowClarityDistance = bad;
        surface.ShallowClarityFloor = 0.05f;
        PackShallowClarityWindow(surface, params);
        EXPECT_EQ(params.ShallowClarityDistance, defaults.ShallowClarityDistance);
        EXPECT_EQ(params.ShallowClarityFloor, 0.05f);
    }
}

// The extraction is what carries an authored window to the GPU block: after an Update the render
// feature holds the surface's window, clamped as PackShallowClarityWindow clamps it.
TEST(OceanQueryTests, ExtractionCarriesTheAuthoredShallowClarityWindowToTheRenderFeature)
{
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::OceanSurface surface{};
    surface.ShallowClarityDistance = 20.0f;
    surface.ShallowClarityFloor = 0.05f;
    world.AddComponentImmediate(entity, surface);

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(feature->HasOcean());
    EXPECT_EQ(feature->GetParams().ShallowClarityDistance, 20.0f);
    EXPECT_EQ(feature->GetParams().ShallowClarityFloor, 0.05f);

    auto* authored = world.GetComponentForWrite<Components::OceanSurface>(entity);
    ASSERT_NE(authored, nullptr);
    authored->ShallowClarityDistance = 0.0f;
    authored->ShallowClarityFloor = 1.5f;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_GT(feature->GetParams().ShallowClarityDistance, 0.0f);
    EXPECT_EQ(feature->GetParams().ShallowClarityFloor, 1.0f);
}

// A directional light shines along the third column of its basis. The surface-to-sun direction
// of the extraction is minus that column, normalized.
TEST(OceanQueryTests, ExtractionTakesTheSunDirectionFromTheThirdBasisColumnOfTheDirectionalLight)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle sun = world.CreateEntity();
    Components::Light light{};
    light.Type = Components::LightType::Directional;
    world.AddComponentImmediate(sun, light);
    // A turn about Y and then about X: the rows of the basis are not its columns.
    const Mathematics::Quaternion turn =
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(0.0f, 1.0f, 0.0f), Mathematics::ToRadians(40.0f)) *
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(1.0f, 0.0f, 0.0f), Mathematics::ToRadians(-25.0f));
    Components::WorldTransform pose{};
    pose.Basis = Components::Transform::FromTRS(Mathematics::WorldPosition{}, turn, Mathematics::Vector3(1.0f, 1.0f, 1.0f)).Basis;
    world.AddComponentImmediate(sun, pose);

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(feature->HasOcean());

    constexpr float32 kDirectionTolerance = 1e-5f;
    const Mathematics::Vector3 towardSun = (Mathematics::Vector3(pose.Basis[2]) * -1.0f).Normalize();
    const Mathematics::Vector4 sunDirection = feature->GetParams().SunDirection;
    EXPECT_NEAR(sunDirection.x, towardSun.x, kDirectionTolerance);
    EXPECT_NEAR(sunDirection.y, towardSun.y, kDirectionTolerance);
    EXPECT_NEAR(sunDirection.z, towardSun.z, kDirectionTolerance);
}

namespace
{
// A directional light that shines straight down (`turn` 0) or `turn` degrees off it.
void AddDirectionalLight(ECS::World& world, const ColorLinear& color, float32 intensity, float32 turn, bool castsLight)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Light light{};
    light.Type = Components::LightType::Directional;
    light.Color[0] = color.r;
    light.Color[1] = color.g;
    light.Color[2] = color.b;
    light.Intensity = intensity;
    light.CastsLight = castsLight;
    world.AddComponentImmediate(entity, light);
    const Mathematics::Quaternion rotation = Mathematics::Quaternion::FromAxisAngle(
        Mathematics::Vector3(1.0f, 0.0f, 0.0f), Mathematics::ToRadians(90.0f + turn));
    Components::WorldTransform pose{};
    pose.Basis = Components::Transform::FromTRS(Mathematics::WorldPosition{}, rotation, Mathematics::Vector3(1.0f, 1.0f, 1.0f)).Basis;
    world.AddComponentImmediate(entity, pose);
}
} // namespace

// The sea's sun is a light of the scene: a scene with no directional light, or with one that casts no light, has none.
TEST(OceanQueryTests, ASeaWithNoLightThatCastsHasNoSunColor)
{
    for (const bool dark : {false, true})
    {
        SCOPED_TRACE(dark ? "a light that casts none" : "no light");
        ECS::World world;
        world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
        if (dark)
            AddDirectionalLight(world, {1.0f, 1.0f, 1.0f, 1.0f}, 50.0f, 0.0f, false);
        Engine::Renderer::RenderServices rs;
        OceanExtractionSystem system(&rs);
        system.Update(world, 1.0f / 60.0f);
        const auto* feature = rs.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        ASSERT_TRUE(feature->HasOcean());
        const ColorLinear& sun = feature->GetParams().SunColor;
        EXPECT_EQ(sun.r, 0.0f);
        EXPECT_EQ(sun.g, 0.0f);
        EXPECT_EQ(sun.b, 0.0f);
    }
}

// The sea takes its sun from the directional light that delivers the most, the one that the shadows belong to, in
// whatever order the lights stand in the world. The color decides with the intensity: a black light delivers nothing.
TEST(OceanQueryTests, TheStrongestDirectionalLightIsTheSeasSun)
{
    for (const bool strongFirst : {false, true})
    {
        SCOPED_TRACE(strongFirst ? "the strong light first" : "the strong light last");
        ECS::World world;
        world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
        if (strongFirst)
            AddDirectionalLight(world, {1.0f, 0.5f, 0.25f, 1.0f}, 50.0f, 30.0f, true);
        AddDirectionalLight(world, {1.0f, 1.0f, 1.0f, 1.0f}, 0.01f, 0.0f, true);
        AddDirectionalLight(world, {0.0f, 0.0f, 0.0f, 1.0f}, 90.0f, -30.0f, true);
        if (!strongFirst)
            AddDirectionalLight(world, {1.0f, 0.5f, 0.25f, 1.0f}, 50.0f, 30.0f, true);
        Engine::Renderer::RenderServices rs;
        OceanExtractionSystem system(&rs);
        system.Update(world, 1.0f / 60.0f);
        const auto* feature = rs.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        ASSERT_TRUE(feature->HasOcean());
        const auto& params = feature->GetParams();
        EXPECT_NEAR(params.SunColor.r, 50.0f, 1.0e-3f);
        EXPECT_NEAR(params.SunColor.g, 25.0f, 1.0e-3f);
        EXPECT_NEAR(params.SunColor.b, 12.5f, 1.0e-3f);
        EXPECT_NEAR(params.SunDirection.y, std::cos(Mathematics::ToRadians(30.0f)), 1.0e-5f);
    }
}

// An interaction body that moves puts one impulse on its path for each path step: at the step's part of the travel
// from the position of the frame before, moved ahead by the velocity times VelocityLead.
TEST(OceanQueryTests, InteractionImpulsesLieOnThePathOfTheBodyAheadByTheVelocityLead)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle body = world.CreateEntity();
    Components::OceanWaterInteraction interaction{};
    interaction.DebugSubsteps = 2u;
    interaction.NestedSphereCount = 1u;
    interaction.VelocityLead = 0.1f;
    // The velocity is the travel over the frame time: no current, wave motion or speed clamp changes it.
    interaction.FlowRelativeVelocity = false;
    interaction.WaveMotionCompensation = 0.0f;
    interaction.SpeedClamp = 0.0f;
    world.AddComponentImmediate(body, interaction);
    Components::WorldTransform transform{};
    transform.Position = Mathematics::WorldPosition{2.0, 0.0, -3.0};
    world.AddComponentImmediate(body, transform);

    Engine::Renderer::RenderServices renderServices;
    OceanExtractionSystem system(&renderServices);
    system.Update(world, kFrameSeconds);
    world.GetComponentForWrite<Components::WorldTransform>(body)->Position = Mathematics::WorldPosition{2.5, 0.0, -2.75};
    system.Update(world, kFrameSeconds);

    // The travel (0.5, 0.25) in 1/60 s is a velocity of (30, 15) m/s, so the lead moves each impulse by (3, 1.5).
    const std::vector<OceanWaveImpulseGPU>& impulses = OceanExtractionSystemTestAccess::Inputs(system).DynamicWaveImpulses;
    ASSERT_EQ(impulses.size(), 2u);
    constexpr float32 kPositionTolerance = 1e-4f;
    EXPECT_NEAR(impulses[0].CenterRadiusAmp[0], 5.25f, kPositionTolerance) << "half of the travel: x 2.25";
    EXPECT_NEAR(impulses[0].CenterRadiusAmp[1], -1.375f, kPositionTolerance) << "half of the travel: z -2.875";
    EXPECT_NEAR(impulses[1].CenterRadiusAmp[0], 5.5f, kPositionTolerance) << "all of the travel: x 2.5";
    EXPECT_NEAR(impulses[1].CenterRadiusAmp[1], -1.25f, kPositionTolerance) << "all of the travel: z -2.75";
}

namespace
{
// Moves an interaction body along X at a constant speed for a number of seconds and returns the sum of its impulses.
float32 SumOfPushesOverAPath(float32 framesPerSecond, float32 speed, float32 seconds, float32 radius, float32 strength)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle body = world.CreateEntity();
    Components::OceanWaterInteraction interaction{};
    interaction.Radius = radius;
    interaction.Strength = strength;
    interaction.NestedSphereCount = 1u;
    interaction.LargeWaveBoost = 0.0f;
    interaction.FlowRelativeVelocity = false;
    interaction.WaveMotionCompensation = 0.0f;
    world.AddComponentImmediate(body, interaction);
    world.AddComponentImmediate(body, Components::WorldTransform{});

    Engine::Renderer::RenderServices renderServices;
    OceanExtractionSystem system(&renderServices);
    system.Update(world, 1.0f / framesPerSecond);
    float32 sum = 0.0f;
    const int frames = static_cast<int>(std::lround(seconds * framesPerSecond));
    for (int frame = 1; frame <= frames; ++frame)
    {
        world.GetComponentForWrite<Components::WorldTransform>(body)->Position.X =
            static_cast<float64>(speed) * frame / framesPerSecond;
        system.Update(world, 1.0f / framesPerSecond);
        for (const OceanWaveImpulseGPU& impulse : OceanExtractionSystemTestAccess::Inputs(system).DynamicWaveImpulses)
            sum += impulse.CenterRadiusAmp[3];
    }
    return sum;
}
} // namespace

// A body pushes the water by its speed times Strength in one pass over its footprint, so a path of three footprints
// holds three such pushes at each frame rate.
TEST(OceanQueryTests, TheInteractionPushOverAPathDoesNotDependOnTheFrameRate)
{
    constexpr float32 kSpeed = 3.0f;
    constexpr float32 kSeconds = 4.0f;
    constexpr float32 kRadius = 2.0f;
    constexpr float32 kStrength = 0.2f;
    constexpr float32 kPasses = kSpeed * kSeconds / (2.0f * kRadius);
    for (const float32 framesPerSecond : {30.0f, 60.0f, 240.0f})
        EXPECT_NEAR(SumOfPushesOverAPath(framesPerSecond, kSpeed, kSeconds, kRadius, kStrength),
                    -kSpeed * kStrength * kPasses, 0.02f)
            << framesPerSecond << " frames per second";
}

// A body that crosses several footprints in one frame gives the push of one pass, for the frame has one impulse center.
TEST(OceanQueryTests, AnInteractionFrameGivesAtMostThePushOfOnePass)
{
    EXPECT_NEAR(SumOfPushesOverAPath(1.0f, 12.0f, 1.0f, 2.0f, 0.1f), -1.2f, 1e-4f) << "three footprints in one frame";
}

// The part of a pass that a large, slow body crosses in one short frame is a small push, and it counts.
TEST(OceanQueryTests, ALargeSlowBodyPushesTheWaterAtAHighFrameRate)
{
    constexpr float32 kExpected = -0.6f * 0.15f * (0.6f * 4.0f / 40.0f);
    for (const float32 framesPerSecond : {30.0f, 240.0f})
        EXPECT_NEAR(SumOfPushesOverAPath(framesPerSecond, 0.6f, 4.0f, 20.0f, 0.15f), kExpected, 1e-4f)
            << framesPerSecond << " frames per second";
}

namespace
{
OceanWaveImpulseGPU ImpulseOf(float32 amplitude, float32 x = 0.0f)
{
    OceanWaveImpulseGPU impulse{};
    impulse.CenterRadiusAmp[0] = x;
    impulse.CenterRadiusAmp[2] = 1.0f;
    impulse.CenterRadiusAmp[3] = amplitude;
    return impulse;
}

// Gives the simulation a frame with `others`, then `pushes` of bodies.
void GiveFrame(OceanDynWaves& waves, const std::vector<float32>& others, const std::vector<float32>& pushes,
               float32 deltaTime)
{
    std::vector<OceanWaveImpulseGPU> impulses;
    for (const float32 amplitude : others)
        impulses.push_back(ImpulseOf(amplitude));
    for (const float32 amplitude : pushes)
        impulses.push_back(ImpulseOf(amplitude));
    waves.SetFrameInputs(impulses.data(), static_cast<uint32>(impulses.size()), 4.0f, 0.2f, deltaTime,
                         static_cast<uint32>(pushes.size()));
}

// The amplitudes that the first step of the frame reads, in their order.
std::vector<float32> AmplitudesOfTheStep(const OceanDynWaves& waves)
{
    OceanDynWavesParamsGPU params{};
    waves.FillParams(params, 0u, 0u);
    std::vector<float32> amplitudes;
    for (uint32 i = 0u; i < params.ImpulseCount; ++i)
        amplitudes.push_back(params.Impulses[i].CenterRadiusAmp[3]);
    return amplitudes;
}

void SetFixedStep(OceanDynWaves& waves, float32 frequency)
{
    waves.ConfigureSimulation(frequency, 3u, 0.1f, 0.6f, 9.81f, 0.75f, 0.4f, 2.0f, 0u, 3u);
}
} // namespace

// Frames that are too short for a fixed step hand the pushes of bodies to the step that comes, in their order. The
// frame after a step starts a new list, also when nothing ran that step.
TEST(OceanQueryTests, ThePushesOfBodiesWaitForTheNextFixedStep)
{
    OceanDynWaves waves;
    SetFixedStep(waves, 20.0f);
    GiveFrame(waves, {}, {0.25f}, 0.01f);
    ASSERT_EQ(waves.GetPendingSubstepCount(), 0u);
    GiveFrame(waves, {}, {0.5f}, 0.04f);
    ASSERT_EQ(waves.GetPendingSubstepCount(), 1u);
    EXPECT_EQ(AmplitudesOfTheStep(waves), (std::vector<float32>{0.25f, 0.5f}));

    waves.FinishSubsteps();
    GiveFrame(waves, {}, {0.75f}, 0.05f);
    ASSERT_EQ(waves.GetPendingSubstepCount(), 1u);
    EXPECT_EQ(AmplitudesOfTheStep(waves), (std::vector<float32>{0.75f}));
    GiveFrame(waves, {}, {1.0f}, 0.05f);
    EXPECT_EQ(AmplitudesOfTheStep(waves), (std::vector<float32>{1.0f})) << "the step before was due and did not run";
}

// An impulse that comes in every frame pushes once in each fixed step, at each frame rate.
TEST(OceanQueryTests, AnImpulseOfEveryFramePushesOnceInEachFixedStep)
{
    for (const int framesPerSecond : {60, 120, 240})
    {
        OceanDynWaves waves;
        SetFixedStep(waves, 60.0f);
        uint32 steps = 0u;
        float32 sum = 0.0f;
        for (int frame = 0; frame < framesPerSecond; ++frame)
        {
            GiveFrame(waves, {-0.5f}, {}, 1.0f / static_cast<float32>(framesPerSecond));
            if (waves.GetPendingSubstepCount() == 0u)
                continue;
            steps += waves.GetPendingSubstepCount();
            for (const float32 amplitude : AmplitudesOfTheStep(waves))
                sum += amplitude;
            waves.FinishSubsteps();
        }
        EXPECT_NEAR(static_cast<float32>(steps), 60.0f, 1.0f) << framesPerSecond << " frames per second";
        EXPECT_FLOAT_EQ(sum, -0.5f * static_cast<float32>(steps)) << framesPerSecond << " frames per second";
    }
}

// A splash of one frame stays in the list while the frames after it bring only pushes of bodies, also when those fill
// the list: then the oldest pushes go.
TEST(OceanQueryTests, ASplashOfOneFrameReachesTheFixedStepAfterFramesOfPushes)
{
    OceanDynWaves waves;
    SetFixedStep(waves, 20.0f);
    GiveFrame(waves, {-2.0f}, {1.0f}, 0.01f);
    GiveFrame(waves, {}, {2.0f, 3.0f}, 0.01f);
    EXPECT_EQ(AmplitudesOfTheStep(waves), (std::vector<float32>{-2.0f, 1.0f, 2.0f, 3.0f}));
    GiveFrame(waves, {-4.0f, -5.0f}, {4.0f}, 0.01f);
    EXPECT_EQ(AmplitudesOfTheStep(waves), (std::vector<float32>{-4.0f, -5.0f, 1.0f, 2.0f, 3.0f, 4.0f}))
        << "newer splashes replace the older one and move the pushes";

    std::vector<float32> pushes;
    for (int i = 5; i < 16; ++i)
        pushes.push_back(static_cast<float32>(i));
    GiveFrame(waves, {}, pushes, 0.01f);
    std::vector<float32> expected{-4.0f, -5.0f};
    for (int i = 2; i < 16; ++i)
        expected.push_back(static_cast<float32>(i));
    ASSERT_EQ(expected.size(), kMaxOceanWaveImpulses);
    EXPECT_EQ(AmplitudesOfTheStep(waves), expected) << "of 17 impulses the oldest push goes";

    pushes.assign(kMaxOceanWaveImpulses, 7.0f);
    pushes.front() = pushes[1] = 6.0f;
    GiveFrame(waves, {}, pushes, 0.02f);
    ASSERT_EQ(waves.GetPendingSubstepCount(), 1u);
    expected.assign(kMaxOceanWaveImpulses, 7.0f);
    expected[0] = -4.0f;
    expected[1] = -5.0f;
    EXPECT_EQ(AmplitudesOfTheStep(waves), expected) << "a frame that fills the list alone";
}

// The centers of waiting impulses go with the anchor when the camera enters the next sector before the step.
TEST(OceanQueryTests, WaitingImpulsesKeepTheirPlaceInTheWorldWhenTheAnchorMoves)
{
    OceanDynWaves waves;
    SetFixedStep(waves, 20.0f);
    const OceanAnchor before{293, 0};
    const OceanAnchor after{294, -1};
    const OceanWaveImpulseGPU first = ImpulseOf(0.25f, 511.5f);
    const OceanWaveImpulseGPU second = ImpulseOf(0.5f, -500.0f);
    waves.SetFrameInputs(&first, 1u, 4.0f, 0.2f, 0.01f, 1u, before);
    waves.SetFrameInputs(&second, 1u, 4.0f, 0.2f, 0.01f, 1u, after);
    OceanDynWavesParamsGPU params{};
    waves.FillParams(params, 0u, 0u);
    ASSERT_EQ(params.ImpulseCount, 2u);
    const Mathematics::Vector3 moved = OceanPointInAnchor(Mathematics::Vector3(511.5f, 0.0f, 0.0f), before, after);
    EXPECT_EQ(params.Impulses[0].CenterRadiusAmp[0], moved.x);
    EXPECT_EQ(params.Impulses[0].CenterRadiusAmp[1], moved.z);
    EXPECT_EQ(params.Impulses[1].CenterRadiusAmp[0], -500.0f);

    waves.SetFrameInputs(nullptr, 0u, 4.0f, 0.2f, 0.03f, 0u, before);
    waves.FillParams(params, 0u, 0u);
    ASSERT_EQ(params.ImpulseCount, 2u);
    EXPECT_EQ(params.Impulses[0].CenterRadiusAmp[0], 511.5f) << "a frame with no impulse moves them too";
}

// A seabed record holds the X and Z of its entity origin and the half extents of its footprint.
TEST(OceanQueryTests, ASeabedRecordHoldsTheXAndZOfItsEntity)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle seabed = world.CreateEntity();
    Components::OceanSeabed bed{};
    bed.ExtentX = 40.0f;
    bed.ExtentZ = 25.0f;
    world.AddComponentImmediate(seabed, bed);
    Components::WorldTransform transform{};
    // Y is not Z, so a record that takes Y for Z shows it.
    transform.Position = Mathematics::WorldPosition{3.25, -8.5, -17.75};
    world.AddComponentImmediate(seabed, transform);

    Engine::Renderer::RenderServices renderServices;
    OceanExtractionSystem system(&renderServices);
    system.Update(world, kFrameSeconds);

    const std::vector<OceanSeabedGPU>& seabeds = OceanExtractionSystemTestAccess::Inputs(system).Seabeds;
    ASSERT_EQ(seabeds.size(), 1u);
    EXPECT_EQ(seabeds[0].OriginExtent[0], 3.25f);
    EXPECT_EQ(seabeds[0].OriginExtent[1], -17.75f);
    EXPECT_EQ(seabeds[0].OriginExtent[2], 40.0f);
    EXPECT_EQ(seabeds[0].OriginExtent[3], 25.0f);
}

// The scheduler hands the ocean a delta of 0 while the world clock is paused, so the wave time holds.
TEST(OceanQueryTests, APausedWorldClockHoldsTheWaveTime)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    Engine::Renderer::RenderServices rs;
    ECS::SystemManager systems;
    systems.AddSystem<OceanExtractionSystem>(&rs);
    systems.Update(world, 0.1f);
    const auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    const float32 held = feature->GetParams().Time;
    ASSERT_GT(held, 0.0f);

    world.GetSimulationClock().SetTimeScale(0.0);
    for (int frame = 0; frame < 5; ++frame)
        systems.Update(world, 0.1f);
    EXPECT_EQ(feature->GetParams().Time, held) << "a paused clock holds the wave time";
}

namespace
{
// Moves the body to worldX, runs one extraction and returns the wave impulses of that frame.
uint32 MoveBodyAndCountImpulses(ECS::World& world, OceanExtractionSystem& system, ECS::EntityHandle body,
                                const OceanRenderFeature& feature, float32 worldX)
{
    world.GetComponentForWrite<Components::WorldTransform>(body)->Position.X = worldX;
    system.Update(world, 1.0f / 60.0f);
    return feature.GetInputStats().DynamicWaveImpulses;
}
} // namespace

// An interaction body injects wave impulses from the position delta to its previous frame:
// none on its first frame, none when still, and none across a jump past TeleportDistance.
TEST(OceanQueryTests, InteractionImpulsesFollowThePositionDeltaToThePreviousFrame)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle body = world.CreateEntity();
    world.AddComponentImmediate(body, Components::OceanWaterInteraction{});
    world.AddComponentImmediate(body, Components::WorldTransform{});

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_EQ(feature->GetInputStats().DynamicWaveImpulses, 0u);
    EXPECT_GT(MoveBodyAndCountImpulses(world, system, body, *feature, 0.25f), 0u);
    EXPECT_EQ(MoveBodyAndCountImpulses(world, system, body, *feature, 0.25f), 0u);
    EXPECT_EQ(MoveBodyAndCountImpulses(world, system, body, *feature, 100.0f), 0u);
    EXPECT_GT(MoveBodyAndCountImpulses(world, system, body, *feature, 100.25f), 0u);
}

// The end of Play restores the world: a body jumps back to its place under the same handle, and that jump is no wake.
TEST(OceanQueryTests, AWorldRestoreThatPutsABodyBackMakesNoWake)
{
    for (const bool headless : {false, true})
    {
        SCOPED_TRACE(headless ? "a headless world" : "a world that is drawn");
        ECS::World world;
        world.SetHeadless(headless);
        world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
        const ECS::EntityHandle body = world.CreateEntity();
        world.AddComponentImmediate(body, Components::OceanWaterInteraction{});
        world.AddComponentImmediate(body, Components::WorldTransform{});
        const std::vector<uint8_t> atTheStartOfPlay = world.SerializeWorld();

        Engine::Renderer::RenderServices rs;
        OceanRenderFeature headlessFeature;
        OceanExtractionSystem system(headless ? nullptr : &rs, headless ? &headlessFeature : nullptr);
        system.Update(world, 1.0f / 60.0f);
        const OceanRenderFeature* feature = headless ? &headlessFeature : rs.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        ASSERT_GT(MoveBodyAndCountImpulses(world, system, body, *feature, 0.25f), 0u);

        world.DeserializeWorld(atTheStartOfPlay);
        ASSERT_TRUE(world.IsValid(body));
        EXPECT_EQ(MoveBodyAndCountImpulses(world, system, body, *feature, 0.0f), 0u);
        EXPECT_GT(MoveBodyAndCountImpulses(world, system, body, *feature, 0.25f), 0u) << "the next run makes no wake";
    }
}

namespace
{
// Moves each body 0.25 m along X, runs one extraction and returns the heap requests of that update on this thread.
uint64_t MoveBodiesAndCountUpdateRequests(ECS::World& world, OceanExtractionSystem& system,
                                          const std::vector<ECS::EntityHandle>& bodies)
{
    for (const ECS::EntityHandle body : bodies)
        world.GetComponentForWrite<Components::WorldTransform>(body)->Position.X += 0.25;
    const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    system.Update(world, 1.0f / 60.0f);
    return scope.Count();
}
} // namespace

// The extraction keeps the lists of its inputs from update to update. Bodies that move in each update fill the wave
// impulse list to its cap in each update, and a warm update asks for no heap memory on its thread.
TEST(OceanQueryTests, AWarmUpdateThatInjectsWaveImpulsesAsksNoHeap)
{
    // Each moving body injects at least one impulse, so the bodies fill the impulse list.
    constexpr uint32 kBodies = kMaxOceanWaveImpulses;
    constexpr int kWarmUpdates = 4;
    constexpr int kCountedUpdates = 8;
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    std::vector<ECS::EntityHandle> bodies;
    for (uint32 index = 0; index < kBodies; ++index)
    {
        const ECS::EntityHandle body = world.CreateEntity();
        world.AddComponentImmediate(body, Components::OceanWaterInteraction{});
        Components::WorldTransform transform{};
        transform.Position.Z = 4.0 * index;
        world.AddComponentImmediate(body, transform);
        bodies.push_back(body);
    }

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    for (int update = 0; update < kWarmUpdates; ++update)
        MoveBodiesAndCountUpdateRequests(world, system, bodies);
    uint64_t requests = 0;
    for (int update = 0; update < kCountedUpdates; ++update)
        requests += MoveBodiesAndCountUpdateRequests(world, system, bodies);

    EXPECT_EQ(feature->GetInputStats().DynamicWaveImpulses, kMaxOceanWaveImpulses);
    RecordProperty("HeapRequestsOfTheCountedUpdates", static_cast<int>(requests));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

// With no OceanSurface the extraction stops after its test for water: it makes no feature and reads no
// body, even when a water body without a surface is in the world.
TEST(OceanQueryTests, AWorldWithNoWaterRunsNoOceanExtraction)
{
    ECS::World world;
    const ECS::EntityHandle body = world.CreateEntity();
    world.AddComponentImmediate(body, Components::OceanWaterBody{});
    world.AddComponentImmediate(body, Components::WorldTransform{});

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(rs.GetFeature<OceanRenderFeature>(), nullptr);

    const OceanRenderFeature& feature = rs.EnsureFeature<OceanRenderFeature>();
    system.Update(world, 1.0f / 60.0f);
    EXPECT_FALSE(feature.HasOcean());
    EXPECT_EQ(feature.GetInputStats().WaterBodyBoxes, 0u);
}

enum class WaterBodyShape
{
    Box,
    Polygon
};

// One ocean and one 10 m square water body 50 m ahead of the forward camera, extracted once.
struct ExtractedWaterBody
{
    ECS::World World;
    Engine::Renderer::RenderServices Services;
    OceanExtractionSystem System{&Services};
    OceanRenderFeature* Feature = nullptr;
    ECS::EntityHandle Body{};

    ExtractedWaterBody(WaterBodyShape shape, bool drawn)
    {
        World.AddComponentImmediate(World.CreateEntity(), Components::OceanSurface{});
        Body = World.CreateEntity();
        if (shape == WaterBodyShape::Box)
        {
            Components::OceanWaterBody body{};
            body.ExtentX = 5.0f;
            body.ExtentZ = 5.0f;
            body.Drawn = drawn;
            World.AddComponentImmediate(Body, body);
        }
        else
        {
            Components::OceanPolygonWaterBody body{};
            body.PointCount = 4u;
            const Mathematics::Vector2 corners[4] = {{-5.0f, -5.0f}, {5.0f, -5.0f}, {5.0f, 5.0f}, {-5.0f, 5.0f}};
            for (uint32 i = 0; i < 4u; ++i)
            {
                body.PointX[i] = corners[i].x;
                body.PointZ[i] = corners[i].y;
            }
            body.Drawn = drawn;
            World.AddComponentImmediate(Body, body);
        }
        World.AddComponentImmediate(Body, Components::WorldTransform{});
        World.GetComponentForWrite<Components::WorldTransform>(Body)->Position.Z = 50.0;
        Feature = &Services.EnsureFeature<OceanRenderFeature>();
        System.Update(World, 1.0f / 60.0f);
    }
};

TEST(OceanQueryTests, WarmMovingWaterBodiesUpdateTheirVolumesWithoutHeapRequests)
{
    for (WaterBodyShape shape : {WaterBodyShape::Box, WaterBodyShape::Polygon})
    {
        ExtractedWaterBody water(shape, true);
        if (shape == WaterBodyShape::Box)
            water.World.GetComponentForWrite<Components::OceanWaterBody>(water.Body)->WaveOverride = true;
        else
            water.World.GetComponentForWrite<Components::OceanPolygonWaterBody>(water.Body)->WaveOverride = true;
        const std::vector<ECS::EntityHandle> bodies = {water.Body};
        float depth = 0.0f;
        EXPECT_FALSE(water.Feature->TestUnderwaterVolume(7.0f, -1.0f, 50.0f, depth));
        for (int update = 0; update < 4; ++update)
            MoveBodiesAndCountUpdateRequests(water.World, water.System, bodies);
        uint64_t requests = 0;
        for (int update = 0; update < 8; ++update)
            requests += MoveBodiesAndCountUpdateRequests(water.World, water.System, bodies);

        // After 12 moves the center is at X = 3 m. The old left edge has moved too.
        EXPECT_TRUE(water.Feature->TestUnderwaterVolume(7.0f, -1.0f, 50.0f, depth));
        EXPECT_FALSE(water.Feature->TestUnderwaterVolume(-4.0f, -1.0f, 50.0f, depth));
        RecordProperty(shape == WaterBodyShape::Box ? "BoxHeapRequests" : "PolygonHeapRequests",
                       static_cast<int>(requests));
        if (Memory::Testing::kEngineAllocationsCounted)
            EXPECT_EQ(requests, 0u);
    }
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
}

// A hidden water body is in no view, under no camera and restores no water in the clip, and its
// surface queries and its confinement of the ocean answer as those of a drawn body.
void ExpectHiddenWaterBodyLeavesEveryViewAndKeepsItsQueries(WaterBodyShape shape)
{
    const Mathematics::Matrix4x4 viewProj = ForwardViewProj();
    ExtractedWaterBody hidden(shape, false);
    ExtractedWaterBody drawn(shape, true);
    ASSERT_TRUE(hidden.Feature->HasOcean());
    ASSERT_TRUE(drawn.Feature->HasOcean());

    EXPECT_FALSE(hidden.Feature->IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 0.0f));
    EXPECT_TRUE(drawn.Feature->IsWaterFootprintInView(viewProj, -1.0f, 3.0f, 0.0f));
    float depth = 0.0f;
    EXPECT_FALSE(hidden.Feature->TestUnderwaterVolume(0.0f, -1.0f, 50.0f, depth));
    EXPECT_TRUE(drawn.Feature->TestUnderwaterVolume(0.0f, -1.0f, 50.0f, depth));
    OceanUnderwaterPortalData hiddenPortals, drawnPortals;
    const ::GameEngine::Rendering::CameraData originCamera = CameraWithItsEyeAtTheOrigin();
    hidden.Feature->FillUnderwaterPortalData(hiddenPortals, originCamera, kMaxOceanUnderwaterPortalVolumes,
                                             kMaxOceanUnderwaterPortalExclusions, kMaxOceanUnderwaterPortalPolygons);
    drawn.Feature->FillUnderwaterPortalData(drawnPortals, originCamera, kMaxOceanUnderwaterPortalVolumes,
                                            kMaxOceanUnderwaterPortalExclusions, kMaxOceanUnderwaterPortalPolygons);
    const bool box = shape == WaterBodyShape::Box;
    EXPECT_EQ(box ? hiddenPortals.Volumes.size() : hiddenPortals.Polygons.size(), 0u);
    EXPECT_EQ(box ? drawnPortals.Volumes.size() : drawnPortals.Polygons.size(), 1u);

    const OceanInputFrameStats& hiddenStats = hidden.Feature->GetInputStats();
    const OceanInputFrameStats& drawnStats = drawn.Feature->GetInputStats();
    EXPECT_EQ(box ? hiddenStats.ClipSources : hiddenStats.ClipPolygons, 0u);
    EXPECT_EQ(box ? drawnStats.ClipSources : drawnStats.ClipPolygons, 1u);

    const OceanSurfaceSample hiddenInside = hidden.Feature->SampleSurface({1.0, 0.0, 52.0});
    const OceanSurfaceSample drawnInside = drawn.Feature->SampleSurface({1.0, 0.0, 52.0});
    EXPECT_TRUE(hiddenInside.Valid);
    EXPECT_EQ(hiddenInside.Valid, drawnInside.Valid);
    EXPECT_EQ(hiddenInside.Height, drawnInside.Height);
    EXPECT_FALSE(hidden.Feature->SampleSurface({1.0, 0.0, 70.0}).Valid);
    EXPECT_EQ(box ? hiddenStats.WaterBodyBoxes : hiddenStats.WaterBodyPolygons, 1u);
}

TEST(OceanQueryTests, AHiddenWaterBodyLeavesEveryViewAndKeepsItsQueries)
{
    ExpectHiddenWaterBodyLeavesEveryViewAndKeepsItsQueries(WaterBodyShape::Box);
}

TEST(OceanQueryTests, AHiddenPolygonWaterBodyLeavesEveryViewAndKeepsItsQueries)
{
    ExpectHiddenWaterBodyLeavesEveryViewAndKeepsItsQueries(WaterBodyShape::Polygon);
}

// The frame the last surface leaves clears the ocean and its parameters. A body and a typed input
// that stay in the world do not make the feature answer: every sample says "no water". Water that
// comes back is extracted again, with its new sea level.
TEST(OceanQueryTests, WaterThatLeavesLeavesNoOldSeaAndWaterThatReturnsIsExtracted)
{
    ECS::World world;
    Components::OceanSurface surface{};
    surface.SeaLevel = 4.0f;
    ECS::EntityHandle ocean = world.CreateEntity();
    world.AddComponentImmediate(ocean, surface);
    const ECS::EntityHandle body = world.CreateEntity();
    world.AddComponentImmediate(body, Components::OceanWaterBody{});
    world.AddComponentImmediate(body, Components::WorldTransform{});
    const ECS::EntityHandle input = world.CreateEntity();
    world.AddComponentImmediate(input, Components::OceanHeightInput{});
    world.AddComponentImmediate(input, Components::WorldTransform{});

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(feature->HasOcean());
    ASSERT_EQ(feature->GetParams().SeaLevel, 4.0f);
    ASSERT_TRUE(feature->SampleSurface({1.0, 0.0, 2.0}).Valid);

    world.DestroyEntityImmediate(ocean);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_FALSE(feature->HasOcean());
    EXPECT_EQ(feature->GetParams().SeaLevel, 0.0f);
    EXPECT_EQ(feature->GetParams().Time, 0.0f);
    EXPECT_FALSE(feature->SampleSurface({1.0, 0.0, 2.0}).Valid);
    const Mathematics::WorldPosition point{1.0, 0.0, 2.0};
    OceanSurfaceSample batch{};
    feature->SampleSurfaces(&point, 1u, &batch);
    EXPECT_FALSE(batch.Valid);

    surface.SeaLevel = 6.0f;
    ocean = world.CreateEntity();
    world.AddComponentImmediate(ocean, surface);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(feature->HasOcean());
    EXPECT_EQ(feature->GetParams().SeaLevel, 6.0f);
    EXPECT_GT(feature->GetParams().Time, 0.0f);
}

// A switched-off OceanRenderer stops the sea, as a switched-off MeshRenderer hides its mesh. The frame
// it goes off clears the ocean; the frame it comes back on extracts the sea again.
TEST(OceanQueryTests, ASwitchedOffOceanRendererStopsTheSea)
{
    ECS::World world;
    Components::OceanSurface surface{};
    surface.SeaLevel = 4.0f;
    const ECS::EntityHandle ocean = world.CreateEntity();
    world.AddComponentImmediate(ocean, surface);
    world.AddComponentImmediate(ocean, Components::OceanRenderer{});
    const ECS::ComponentTypeId rendererType = ECS::GetComponentTypeId<Components::OceanRenderer>();

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(feature->HasOcean());

    ASSERT_TRUE(world.SetComponentEnabledImmediate(ocean, rendererType, false));
    system.Update(world, 1.0f / 60.0f);
    EXPECT_FALSE(feature->HasOcean());
    EXPECT_EQ(feature->GetParams().SeaLevel, 0.0f);
    EXPECT_FALSE(feature->SampleSurface({1.0, 0.0, 2.0}).Valid);

    ASSERT_TRUE(world.SetComponentEnabledImmediate(ocean, rendererType, true));
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(feature->HasOcean());
    EXPECT_EQ(feature->GetParams().SeaLevel, 4.0f);
}

// A scene with an OceanSurface and no OceanRenderer draws the sea with the default renderer settings.
TEST(OceanQueryTests, AnAbsentOceanRendererDrawsTheSeaWithTheDefaults)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_TRUE(feature->HasOcean());
}

// With two renderers a switched-off one is skipped, and the switched-on one configures the sea.
// The switched-off renderer has the lower handle, so only the switched-on renderer qualifies.
TEST(OceanQueryTests, ASwitchedOffRendererWithTheLowerHandleDoesNotConfigureTheSea)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    Components::OceanRenderer offRenderer{};
    offRenderer.MaxActiveDepthCaches = 3u;
    const ECS::EntityHandle off = world.CreateEntity();
    world.AddComponentImmediate(off, offRenderer);
    ASSERT_TRUE(
        world.SetComponentEnabledImmediate(off, ECS::GetComponentTypeId<Components::OceanRenderer>(), false));
    Components::OceanRenderer onRenderer{};
    onRenderer.MaxActiveDepthCaches = 5u;
    const ECS::EntityHandle on = world.CreateEntity();
    world.AddComponentImmediate(on, onRenderer);
    world.AddComponentImmediate(on, Components::WorldTransform{});

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_TRUE(feature->HasOcean());
    EXPECT_EQ(feature->GetInputStats().SavedDepthCacheBudget, 5u);
}

// Of two seas, each with its surface, waves and renderer on one entity, the first one in the Hierarchy gives all three,
// whichever comes first in the storage.
TEST(OceanQueryTests, TheSeaTakesTheFirstSurfaceWavesAndRendererInTheHierarchy)
{
    constexpr float kFirstWaves = 0.25f;
    constexpr float kSecondWaves = 0.75f;
    constexpr uint32 kFirstDepthBudget = 3u;
    constexpr uint32 kSecondDepthBudget = 7u;
    const auto addSea =
        [](ECS::World& world, bool named, std::int32_t place, float seaLevel, uint32 depthBudget, float waves)
    {
        const ECS::EntityHandle entity = world.CreateEntity();
        if (named)
            world.AddComponentImmediate(entity, Components::MakeName("Listed first"));
        world.AddComponentImmediate(entity, Components::HierarchyOrder{place});
        Components::OceanSurface surface{};
        surface.SeaLevel = seaLevel;
        world.AddComponentImmediate(entity, surface);
        Components::OceanRenderer renderer{};
        renderer.MaxActiveDepthCaches = depthBudget;
        world.AddComponentImmediate(entity, renderer);
        Components::OceanWaveSpectrum spectrum{};
        spectrum.Multiplier = waves;
        world.AddComponentImmediate(entity, spectrum);
    };

    for (const bool secondIsStoredFirst : {false, true})
    {
        SCOPED_TRACE(secondIsStoredFirst);
        ECS::World world;
        if (secondIsStoredFirst)
            addSea(world, false, 10, 9.0f, kSecondDepthBudget, kSecondWaves);
        addSea(world, true, 0, 4.0f, kFirstDepthBudget, kFirstWaves);
        if (!secondIsStoredFirst)
            addSea(world, false, 10, 9.0f, kSecondDepthBudget, kSecondWaves);

        Engine::Renderer::RenderServices renderServices;
        OceanExtractionSystem system(&renderServices);
        system.Update(world, kFrameSeconds);
        OceanRenderFeature* feature = renderServices.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        ASSERT_TRUE(feature->HasOcean());
        EXPECT_FLOAT_EQ(feature->GetParams().SeaLevel, 4.0f);
        EXPECT_EQ(feature->GetInputStats().SavedDepthCacheBudget, kFirstDepthBudget);
        OceanFFTParamsGPU waves{};
        feature->GetFFT().FillParams(waves);
        EXPECT_FLOAT_EQ(waves.Multiplier, kFirstWaves);
    }
}

// Of two switched-on renderers with no place in the Hierarchy, the lower entity handle configures the sea across
// component toggles, entity toggles, remove/add cycles and reverse archetype insertion order.
TEST(OceanQueryTests, LowestHandleSwitchedOnOceanRendererWinsAcrossToggles)
{
    constexpr uint32 kHighQualityTier = 2u;
    constexpr uint32 kMediumQualityTier = 1u;
    constexpr uint32 kLowerDepthBudget = 3u;
    constexpr uint32 kHigherDepthBudget = 7u;
    constexpr uint32 kLowerLodCount = 3u;
    constexpr uint32 kHigherLodCount = 2u;

    Components::OceanRenderer lowerRenderer{};
    lowerRenderer.QualityOverride = kHighQualityTier;
    lowerRenderer.MaxActiveDepthCaches = kLowerDepthBudget;
    lowerRenderer.LodCount = kLowerLodCount;

    Components::OceanRenderer higherRenderer{};
    higherRenderer.QualityOverride = kMediumQualityTier;
    higherRenderer.MaxActiveDepthCaches = kHigherDepthBudget;
    higherRenderer.LodCount = kHigherLodCount;

    const ECS::ComponentTypeId rendererType = ECS::GetComponentTypeId<Components::OceanRenderer>();

    {
        ECS::World world;
        world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
        const ECS::EntityHandle lowerEntity = world.CreateEntity();
        const ECS::EntityHandle higherEntity = world.CreateEntity();
        ASSERT_LT(lowerEntity, higherEntity);
        world.AddComponentImmediate(lowerEntity, lowerRenderer);
        world.AddComponentImmediate(higherEntity, higherRenderer);

        Engine::Renderer::RenderServices renderServices;
        OceanExtractionSystem system(&renderServices);
        system.Update(world, kFrameSeconds);
        const OceanRenderFeature* feature = renderServices.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        ASSERT_TRUE(feature->HasOcean());
        EXPECT_EQ(feature->GetInputStats().SavedDepthCacheBudget, kLowerDepthBudget);
        EXPECT_EQ(feature->GetLodCountLimit(), kLowerLodCount);
        EXPECT_TRUE(feature->IsFlowEnabled());
        EXPECT_TRUE(feature->IsDynWavesEnabled());

        // Switching the lower-handle renderer off hands configuration to the remaining renderer.
        ASSERT_TRUE(world.SetComponentEnabledImmediate(lowerEntity, rendererType, false));
        system.Update(world, kFrameSeconds);
        EXPECT_EQ(feature->GetInputStats().SavedDepthCacheBudget, kHigherDepthBudget);
        EXPECT_EQ(feature->GetLodCountLimit(), kHigherLodCount);
        EXPECT_FALSE(feature->IsFlowEnabled());
        EXPECT_FALSE(feature->IsDynWavesEnabled());

        // Switching the lower-handle renderer back on moves it after the other row in storage;
        // the lower handle still configures the sea.
        ASSERT_TRUE(world.SetComponentEnabledImmediate(lowerEntity, rendererType, true));
        system.Update(world, kFrameSeconds);
        EXPECT_EQ(feature->GetInputStats().SavedDepthCacheBudget, kLowerDepthBudget);
        EXPECT_EQ(feature->GetLodCountLimit(), kLowerLodCount);
        EXPECT_TRUE(feature->IsFlowEnabled());
        EXPECT_TRUE(feature->IsDynWavesEnabled());

        // Deactivating and reactivating the lower-handle entity preserves the same choice.
        ASSERT_TRUE(world.SetEntityEnabledImmediate(lowerEntity, false));
        system.Update(world, kFrameSeconds);
        EXPECT_EQ(feature->GetInputStats().SavedDepthCacheBudget, kHigherDepthBudget);
        EXPECT_EQ(feature->GetLodCountLimit(), kHigherLodCount);
        ASSERT_TRUE(world.SetEntityEnabledImmediate(lowerEntity, true));
        system.Update(world, kFrameSeconds);
        EXPECT_EQ(feature->GetInputStats().SavedDepthCacheBudget, kLowerDepthBudget);
        EXPECT_EQ(feature->GetLodCountLimit(), kLowerLodCount);

        // Removing and re-adding OceanRenderer on the lower-handle entity preserves the same choice.
        world.RemoveComponentImmediate<Components::OceanRenderer>(lowerEntity);
        system.Update(world, kFrameSeconds);
        EXPECT_EQ(feature->GetInputStats().SavedDepthCacheBudget, kHigherDepthBudget);
        EXPECT_EQ(feature->GetLodCountLimit(), kHigherLodCount);
        world.AddComponentImmediate(lowerEntity, lowerRenderer);
        system.Update(world, kFrameSeconds);
        EXPECT_EQ(feature->GetInputStats().SavedDepthCacheBudget, kLowerDepthBudget);
        EXPECT_EQ(feature->GetLodCountLimit(), kLowerLodCount);
    }

    {
        // Adding OceanRenderer to the higher handle first places it ahead in archetype storage;
        // the lower handle still wins.
        ECS::World world;
        world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
        const ECS::EntityHandle lowerEntity = world.CreateEntity();
        const ECS::EntityHandle higherEntity = world.CreateEntity();
        ASSERT_LT(lowerEntity, higherEntity);
        world.AddComponentImmediate(higherEntity, higherRenderer);
        world.AddComponentImmediate(lowerEntity, lowerRenderer);

        Engine::Renderer::RenderServices renderServices;
        OceanExtractionSystem system(&renderServices);
        system.Update(world, kFrameSeconds);
        const OceanRenderFeature* feature = renderServices.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        EXPECT_EQ(feature->GetInputStats().SavedDepthCacheBudget, kLowerDepthBudget);
        EXPECT_EQ(feature->GetLodCountLimit(), kLowerLodCount);
        EXPECT_TRUE(feature->IsFlowEnabled());
    }
}

// An OceanRenderer on an inactive entity stops the sea, as a switched-off one does. The surface is on
// a second entity, so only the renderer's entity changes state.
TEST(OceanQueryTests, AnInactiveOceanRendererEntityStopsTheSea)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle renderer = world.CreateEntity();
    world.AddComponentImmediate(renderer, Components::OceanRenderer{});

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(feature->HasOcean());

    ASSERT_TRUE(world.SetEntityEnabledImmediate(renderer, false));
    system.Update(world, 1.0f / 60.0f);
    EXPECT_FALSE(feature->HasOcean());

    ASSERT_TRUE(world.SetEntityEnabledImmediate(renderer, true));
    system.Update(world, 1.0f / 60.0f);
    EXPECT_TRUE(feature->HasOcean());
}

// A surface is water with no renderer or a switched-on one; a renderer that is switched off or on an
// inactive entity turns the water off. A world with no surface has no water.
TEST(OceanQueryTests, HasOceanWaterFollowsTheRendererSwitchAndItsEntity)
{
    ECS::World world;
    EXPECT_FALSE(HasOceanWater(world));
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    EXPECT_TRUE(HasOceanWater(world)) << "no renderer";

    const ECS::EntityHandle renderer = world.CreateEntity();
    world.AddComponentImmediate(renderer, Components::OceanRenderer{});
    EXPECT_TRUE(HasOceanWater(world)) << "a switched-on renderer";

    const ECS::ComponentTypeId rendererType = ECS::GetComponentTypeId<Components::OceanRenderer>();
    ASSERT_TRUE(world.SetComponentEnabledImmediate(renderer, rendererType, false));
    EXPECT_FALSE(HasOceanWater(world)) << "a switched-off renderer";

    ASSERT_TRUE(world.SetComponentEnabledImmediate(renderer, rendererType, true));
    ASSERT_TRUE(world.SetEntityEnabledImmediate(renderer, false));
    EXPECT_FALSE(HasOceanWater(world)) << "a renderer on an inactive entity";
}

// With no water no extraction frame serves the queue, so a queued surface query is answered when it
// is made, and the answer says "no water".
TEST(OceanQueryTests, AWorldWithNoWaterAnswersAQueuedSurfaceQueryWhenItIsMade)
{
    OceanRenderFeature feature;
    const Mathematics::WorldPosition points[2] = {{1.0, 0.0, 2.0}, {-4.0, 0.0, 5.0}};

    const OceanSurfaceQueryHandle queued = feature.EnqueueSurfaceQueries(points, 2u);
    ASSERT_TRUE(feature.IsSurfaceQueryReady(queued));
    OceanSurfaceSample samples[2]{};
    ASSERT_TRUE(feature.CopySurfaceQueryResults(queued, samples, 2u));
    EXPECT_FALSE(samples[0].Valid);
    EXPECT_FALSE(samples[1].Valid);
}

// With no water no extraction frame advances the collision provider, so a collision query completes
// when it is made, and its status says the provider has no water to answer from.
TEST(OceanQueryTests, AWorldWithNoWaterAnswersACollisionQueryWhenItIsMade)
{
    OceanRenderFeature feature;
    const Mathematics::WorldPosition points[2] = {{1.0, 0.0, 2.0}, {-4.0, 0.0, 5.0}};

    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    OceanCollisionQueryDesc query{};
    query.Owner = 5u;
    query.Points = points;
    query.Count = 2u;
    const OceanCollisionQueryHandle collision = provider.Submit(query);
    ASSERT_NE(collision, 0u);
    EXPECT_EQ(provider.GetStatus(collision), OceanQueryStatus::ProviderUnavailable);
}

// A collision query made after the water leaves copies no result of the water that left.
TEST(OceanQueryTests, ACollisionQueryAfterTheWaterLeavesCopiesNoOldResult)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(OceanParamsGPU{});
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    provider.SetMode(OceanCollisionProviderMode::AnalyticGerstner);
    const Mathematics::WorldPosition points[2] = {{1.0, 0.0, 2.0}, {-4.0, 0.0, 5.0}};
    OceanCollisionQueryDesc query{};
    query.Owner = 5u;
    query.Points = points;
    query.Count = 2u;
    const OceanCollisionQueryHandle handle = provider.Submit(query);
    provider.Update();
    OceanSurfaceSample samples[2]{};
    ASSERT_TRUE(provider.CopyResults(handle, samples, nullptr, 2u));

    feature.SetHasOcean(false);
    EXPECT_EQ(provider.Submit(query), handle);
    EXPECT_EQ(provider.GetStatus(handle), OceanQueryStatus::ProviderUnavailable);
    EXPECT_FALSE(provider.CopyResults(handle, samples, nullptr, 2u));
}

// Cancel forgets the owner of the cancelled query and keeps the query of every other owner.
TEST(OceanQueryTests, CollisionProviderCancelForgetsOnlyItsOwner)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    const Mathematics::WorldPosition point{1.0, 0.0, 2.0};
    OceanCollisionQueryDesc query{};
    query.Points = &point;
    query.Count = 1u;
    query.Owner = 1u;
    const OceanCollisionQueryHandle first = provider.Submit(query);
    query.Owner = 2u;
    const OceanCollisionQueryHandle second = provider.Submit(query);

    ASSERT_TRUE(provider.Cancel(first));
    EXPECT_EQ(provider.GetStatus(first), OceanQueryStatus::InvalidArgument);
    EXPECT_EQ(provider.Submit(query), second);
    query.Owner = 1u;
    EXPECT_NE(provider.Submit(query), first);
}

// The extraction system resolves settings assets through the engine's asset manager and hears its file notices.
class OceanSettingsFileNoticeTest : public testing::Test
{
protected:
    static inline std::filesystem::path s_Workspace;
    static inline std::filesystem::path s_PreviousDirectory;

    // The engine makes the workspace the working directory; the tests after this suite need the old one.
    static void SetUpTestSuite()
    {
        s_PreviousDirectory = std::filesystem::current_path();
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        s_Workspace = std::filesystem::temp_directory_path() / ("ocean-settings-notice-" + GUID::Generate().ToString());
        std::filesystem::create_directories(s_Workspace);
        ApplicationConfig config;
        config.WorkspaceDirectory = s_Workspace.string();
        ASSERT_TRUE(engine.Initialize(config));
    }

    static void TearDownTestSuite()
    {
        EngineCore::GetInstance().Shutdown();
        std::filesystem::current_path(s_PreviousDirectory);
        std::error_code ec;
        std::filesystem::remove_all(s_Workspace, ec);
    }
};

namespace
{
// Registers `folder` as an asset source and gives the id of `file` in it.
GUID RegisterOceanAsset(const std::filesystem::path& folder, const std::filesystem::path& file, const char* alias)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    AssetSourceDesc source;
    source.Alias = alias;
    source.Root = folder;
    source.DerivedIdentity = true;
    source.RequiresScan = true;
    EXPECT_TRUE(assets.RegisterSource(source));
    assets.WaitForStartupScan(alias);
    return assets.ResolveAssetGuid(file, alias);
}

// The ocean asset caches' release hold in seconds, the unit of an update's time step.
float32 ReleaseHoldSeconds()
{
    return std::chrono::duration<float32>(kAssetReleaseHoldMilliseconds).count();
}

// Writes `text` to `path` the way an Editor save does: announced, written, then reported to the asset manager.
void SaveAsTheEditorDoes(const std::filesystem::path& path, const std::string& text)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ExpectedAssetWrite write = assets.ExpectWrite(path);
    std::ofstream(path, std::ios::trunc) << text;
    write.Report(path);
}
} // namespace

// The settings reach the ocean through the asset manager's load. A steady update asks for nothing and reads no
// file time. A save is reloaded by the asset manager and reaches the ocean on its next update.
TEST_F(OceanSettingsFileNoticeTest, ASavedSettingsAssetReachesTheOceanThroughTheReload)
{
    const std::filesystem::path folder = s_Workspace / "OceanSettings";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Collision.oceansettings";
    OceanSettingsAsset settings;
    settings.Kind = OceanSettingsKind::AnimatedWavesCollision;
    settings.AnimatedWavesCollision.MaximumQueryPoints = 100u;
    ASSERT_TRUE(settings.SaveJson(path));
    const GUID guid = RegisterOceanAsset(folder, path, "oceansettings");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    Components::OceanRenderer renderer{};
    renderer.AnimatedWavesCollisionSettings.Set(guid);
    world.AddComponentImmediate(world.CreateEntity(), renderer);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 1u);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_NE(assets.LoadAssetAsync(guid).get(), nullptr);
    system.Update(world, 1.0f / 60.0f);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature->GetCollisionProvider());
    ASSERT_EQ(provider.GetMaxQueryPoints(), 100u);
    for (int update = 0; update < 8; ++update)
    {
        system.Update(world, 1.0f / 60.0f);
        EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);
        EXPECT_EQ(feature->GetInputStats().AssetChangeLocks, 0u);
    }

    assets.SetHotReloadEnabled(true);
    settings.AnimatedWavesCollision.MaximumQueryPoints = 200u;
    ASSERT_TRUE(settings.SaveJson(path));
    std::string text;
    ASSERT_TRUE(ReadFileTextShared(path, text));
    SaveAsTheEditorDoes(path, text);
    assets.Update();
    assets.SetHotReloadEnabled(false);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(provider.GetMaxQueryPoints(), 200u);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);
    EXPECT_EQ(feature->GetInputStats().AssetChangeLocks, 1u);
}

// A preset whose load fails is asked for once over many updates, and again after the asset system reports a
// change of its file. Two notices of one save give one request. The fixed preset reaches the ocean.
TEST_F(OceanSettingsFileNoticeTest, AFailedPresetIsAskedForAgainOnlyAfterAChangeOfItsFile)
{
    const std::filesystem::path folder = s_Workspace / "OceanPresets";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Broken.oceanpreset";
    std::ofstream(path, std::ios::trunc) << "{ not json";
    const GUID guid = RegisterOceanAsset(folder, path, "oceanpresets");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle rendererEntity = world.CreateEntity();
    world.AddComponentImmediate(rendererEntity, Components::OceanRenderer{});
    Components::OceanPresetBinding binding{};
    binding.Preset.Set(guid);
    world.AddComponentImmediate(rendererEntity, binding);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    uint32 requests = 0u;
    for (int update = 0; update < 10; ++update)
    {
        system.Update(world, 1.0f / 60.0f);
        requests += rs.GetFeature<OceanRenderFeature>()->GetInputStats().AssetRequests;
        if (update == 0)
            (void)assets.LoadAssetAsync(guid).get();
    }
    EXPECT_EQ(requests, 1u);

    // The writer's report and a second notice of the same save. The asset manager drops the file watcher's
    // echo of a reported write, so the test sends the second notice itself.
    SaveAsTheEditorDoes(path, "{ still not json");
    assets.GetEventDispatcher().DispatchEvent(AssetEvents::AssetModified(guid, AssetType::OceanPreset, path));
    requests = 0u;
    for (int update = 0; update < 4; ++update)
    {
        system.Update(world, 1.0f / 60.0f);
        requests += rs.GetFeature<OceanRenderFeature>()->GetInputStats().AssetRequests;
        (void)assets.LoadAssetAsync(guid).get();
    }
    EXPECT_EQ(requests, 1u);

    SaveAsTheEditorDoes(path, "{\"FormatVersion\": 1, \"Values\": {\"Renderer.LodCount\": 3}}");
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(rs.GetFeature<OceanRenderFeature>()->GetInputStats().AssetRequests, 1u);
    ASSERT_NE(assets.LoadAssetAsync(guid).get(), nullptr);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(rs.GetFeature<OceanRenderFeature>()->GetLodCountLimit(), 3u);
}

// A preset that is saved after its first load failed, but before the ocean took the failed result, is asked for
// again and reaches the ocean.
TEST_F(OceanSettingsFileNoticeTest, APresetSavedBeforeTheOceanTakesItsFailedLoadReachesTheOcean)
{
    const std::filesystem::path folder = s_Workspace / "OceanPresetsSavedInFlight";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Fixed.oceanpreset";
    std::ofstream(path, std::ios::trunc) << "{ not json";
    const GUID guid = RegisterOceanAsset(folder, path, "oceanpresetssavedinflight");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle rendererEntity = world.CreateEntity();
    world.AddComponentImmediate(rendererEntity, Components::OceanRenderer{});
    Components::OceanPresetBinding binding{};
    binding.Preset.Set(guid);
    world.AddComponentImmediate(rendererEntity, binding);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    system.Update(world, 1.0f / 60.0f);
    ASSERT_EQ(assets.LoadAssetAsync(guid).get(), nullptr);
    SaveAsTheEditorDoes(path, "{\"FormatVersion\": 1, \"Values\": {\"Renderer.LodCount\": 3}}");
    system.Update(world, 1.0f / 60.0f);
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(assets.LoadAssetAsync(guid).get(), nullptr);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(rs.GetFeature<OceanRenderFeature>()->GetLodCountLimit(), 3u);
}

// A failed preset that no ocean uses any more is not asked for again when its file changes.
TEST_F(OceanSettingsFileNoticeTest, APresetThatNoOceanUsesIsNotAskedForAfterAChange)
{
    const std::filesystem::path folder = s_Workspace / "OceanPresetsUnbound";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Broken.oceanpreset";
    std::ofstream(path, std::ios::trunc) << "{ not json";
    const GUID guid = RegisterOceanAsset(folder, path, "oceanpresetsunbound");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle rendererEntity = world.CreateEntity();
    world.AddComponentImmediate(rendererEntity, Components::OceanRenderer{});
    Components::OceanPresetBinding binding{};
    binding.Preset.Set(guid);
    world.AddComponentImmediate(rendererEntity, binding);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    system.Update(world, 1.0f / 60.0f);
    ASSERT_EQ(assets.LoadAssetAsync(guid).get(), nullptr);
    system.Update(world, 1.0f / 60.0f);
    world.GetComponentForWrite<Components::OceanPresetBinding>(rendererEntity)->Preset.Set(GUID::Null());
    system.Update(world, 1.0f / 60.0f);

    SaveAsTheEditorDoes(path, "{ still not json");
    assets.GetEventDispatcher().DispatchEvent(AssetEvents::AssetModified(guid, AssetType::OceanPreset, path));
    for (int update = 0; update < 8; ++update)
    {
        system.Update(world, 1.0f / 60.0f);
        EXPECT_EQ(rs.GetFeature<OceanRenderFeature>()->GetInputStats().AssetRequests, 0u);
    }
}

// A preset whose binding is removed while it loads, and whose file changes during that load, leaves no load held
// once the load ends, and the cache lets it go after the hold. When an ocean uses it again, one request takes the
// resident preset on that update.
TEST_F(OceanSettingsFileNoticeTest, APresetUnboundWhileItLoadsLeavesNoLoadHeld)
{
    const std::filesystem::path folder = s_Workspace / "OceanPresetsUnboundInFlight";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Renderer.oceanpreset";
    OceanPresetAsset preset;
    preset.Set("Renderer.LodCount", uint64{3u});
    ASSERT_TRUE(preset.SaveJson(path));
    const GUID guid = RegisterOceanAsset(folder, path, "oceanpresetsunboundinflight");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle rendererEntity = world.CreateEntity();
    world.AddComponentImmediate(rendererEntity, Components::OceanRenderer{});
    Components::OceanPresetBinding binding{};
    binding.Preset.Set(guid);
    world.AddComponentImmediate(rendererEntity, binding);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    system.Update(world, 1.0f / 60.0f);
    auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 1u);
    world.GetComponentForWrite<Components::OceanPresetBinding>(rendererEntity)->Preset.Set(GUID::Null());
    assets.GetEventDispatcher().DispatchEvent(AssetEvents::AssetModified(guid, AssetType::OceanPreset, path));
    ASSERT_NE(assets.LoadAssetAsync(guid).get(), nullptr);
    for (int update = 0; update < 4; ++update)
    {
        system.Update(world, 1.0f / 60.0f);
        EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);
    }
    EXPECT_EQ(feature->GetInputStats().AssetLoadsInFlight, 0u);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);

    world.GetComponentForWrite<Components::OceanPresetBinding>(rendererEntity)->Preset.Set(guid);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetLodCountLimit(), 3u);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 1u);
}

// Render services with no device have no texture service. A water body whose material preset names a foam and
// a normal texture still reaches the ocean, and the ocean publishes its water.
TEST_F(OceanSettingsFileNoticeTest, AWaterBodyMaterialWithTexturesReachesTheOceanWithNoDevice)
{
    const std::filesystem::path folder = s_Workspace / "OceanMaterialPresets";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Lake.oceanpreset";
    OceanPresetAsset preset;
    preset.Set("Surface.FoamTexture", GUID::Generate().ToString());
    preset.Set("Surface.NormalTexture", GUID::Generate().ToString());
    ASSERT_TRUE(preset.SaveJson(path));
    const GUID guid = RegisterOceanAsset(folder, path, "oceanmaterialpresets");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle body = world.CreateEntity();
    Components::OceanWaterBody water{};
    water.MaterialOverride.Set(guid);
    world.AddComponentImmediate(body, water);
    world.AddComponentImmediate(body, Components::WorldTransform{});
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    ASSERT_NE(EngineCore::GetInstance().GetAssetManager().LoadAssetAsync(guid).get(), nullptr);
    system.Update(world, 1.0f / 60.0f);

    const auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_TRUE(feature->HasOcean());
    EXPECT_EQ(feature->GetInputStats().WaterBodyBoxes, 1u);
}

// A saved preset is reloaded by the asset manager and reaches the ocean on its next update. The renderer's
// LOD count is the preset value; the default scales cap it at 4, so 3 and 2 show the preset as is.
TEST_F(OceanSettingsFileNoticeTest, ASavedPresetReachesTheOceanThroughTheReload)
{
    const std::filesystem::path folder = s_Workspace / "OceanRendererPresets";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Renderer.oceanpreset";
    OceanPresetAsset preset;
    preset.Set("Renderer.LodCount", uint64{3u});
    ASSERT_TRUE(preset.SaveJson(path));
    const GUID guid = RegisterOceanAsset(folder, path, "oceanrendererpresets");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle rendererEntity = world.CreateEntity();
    world.AddComponentImmediate(rendererEntity, Components::OceanRenderer{});
    Components::OceanPresetBinding binding{};
    binding.Preset.Set(guid);
    world.AddComponentImmediate(rendererEntity, binding);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_NE(assets.LoadAssetAsync(guid).get(), nullptr);
    system.Update(world, 1.0f / 60.0f);
    auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_EQ(feature->GetLodCountLimit(), 3u);

    assets.SetHotReloadEnabled(true);
    preset.Set("Renderer.LodCount", uint64{2u});
    ASSERT_TRUE(preset.SaveJson(path));
    std::string text;
    ASSERT_TRUE(ReadFileTextShared(path, text));
    SaveAsTheEditorDoes(path, text);
    assets.Update();
    assets.SetHotReloadEnabled(false);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetLodCountLimit(), 2u);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);
}

TEST_F(OceanSettingsFileNoticeTest, WaterBodyPresetDeterminesWhetherTheInlineSpectrumIsShared)
{
    const auto root = s_Workspace / "WaterBodySpectrumPresets";
    for (bool local : {true, false})
    {
        const auto folder = root / (local ? "Local" : "Shared");
        std::filesystem::create_directories(folder);
        const auto path = folder / (local ? "Local.oceanpreset" : "Shared.oceanpreset");
        OceanPresetAsset preset;
        preset.Set("WaterBody.UseLocalSpectrum", local);
        ASSERT_TRUE(preset.SaveJson(path));
        const GUID guid = RegisterOceanAsset(folder, path, local ? "localwater" : "sharedwater");
        ASSERT_FALSE(guid.IsNull());

        ECS::World world;
        const auto water = world.CreateEntity();
        world.AddComponentImmediate(water, Components::OceanSurface{});
        world.AddComponentImmediate(water, Components::OceanRenderer{});
        world.AddComponentImmediate(water, Components::WorldTransform{});
        Components::OceanPresetBinding binding{};
        binding.Preset.Set(guid);
        world.AddComponentImmediate(water, binding);
        Components::OceanWaveSpectrum spectrum{};
        spectrum.Multiplier = 0.25f;
        world.AddComponentImmediate(water, spectrum);
        if (local)
        {
            world.AddComponentImmediate(water, Components::OceanWaterBody{});
        }
        else
        {
            Components::OceanPolygonWaterBody polygon{};
            polygon.UseLocalSpectrum = true;
            world.AddComponentImmediate(water, polygon);
        }

        Engine::Renderer::RenderServices services;
        OceanExtractionSystem system(&services);
        system.Update(world, kFrameSeconds);
        ASSERT_NE(EngineCore::GetInstance().GetAssetManager().LoadAssetAsync(guid).get(), nullptr);
        system.Update(world, kFrameSeconds);
        auto* feature = services.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        OceanFFTParamsGPU fft{};
        feature->GetFFT().FillParams(fft);
        EXPECT_FLOAT_EQ(fft.Multiplier, local ? Components::OceanWaveSpectrum{}.Multiplier : spectrum.Multiplier);
    }
}

// A higher-handle renderer visited earlier in archetype order does not leak its preset binding
// onto a lower-handle renderer that carries no preset binding.
TEST_F(OceanSettingsFileNoticeTest, LowerHandleRendererWithoutPresetDoesNotInheritHigherHandlePreset)
{
    constexpr uint32 kLowerLodCount = 3u;
    constexpr uint64 kHigherPresetLodCount = 2u;

    const std::filesystem::path folder = s_Workspace / "OceanRendererPresetNonLeak";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "HigherRenderer.oceanpreset";
    OceanPresetAsset preset;
    preset.Set("Renderer.LodCount", kHigherPresetLodCount);
    ASSERT_TRUE(preset.SaveJson(path));
    const GUID guid = RegisterOceanAsset(folder, path, "oceanrendererpresetnonleak");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle lowerEntity = world.CreateEntity();
    const ECS::EntityHandle higherEntity = world.CreateEntity();
    ASSERT_LT(lowerEntity, higherEntity);

    Components::OceanRenderer lowerRenderer{};
    lowerRenderer.LodCount = kLowerLodCount;
    Components::OceanRenderer higherRenderer{};
    higherRenderer.LodCount = 4u;
    Components::OceanPresetBinding higherBinding{};
    higherBinding.Preset.Set(guid);

    // Create the preset-bound archetype first so storage iteration visits the higher handle first.
    world.AddComponentImmediate(higherEntity, higherBinding);
    world.AddComponentImmediate(higherEntity, higherRenderer);
    world.AddComponentImmediate(lowerEntity, lowerRenderer);

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_NE(assets.LoadAssetAsync(guid).get(), nullptr);

    Engine::Renderer::RenderServices renderServices;
    OceanExtractionSystem system(&renderServices);
    system.Update(world, kFrameSeconds);
    const OceanRenderFeature* feature = renderServices.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_EQ(feature->GetLodCountLimit(), kLowerLodCount);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);

    const ECS::ComponentTypeId rendererType = ECS::GetComponentTypeId<Components::OceanRenderer>();
    ASSERT_TRUE(world.SetComponentEnabledImmediate(lowerEntity, rendererType, false));
    system.Update(world, kFrameSeconds);
    ASSERT_NE(assets.LoadAssetAsync(guid).get(), nullptr);
    system.Update(world, kFrameSeconds);
    EXPECT_EQ(feature->GetLodCountLimit(), static_cast<uint32>(kHigherPresetLodCount));

    ASSERT_TRUE(world.SetComponentEnabledImmediate(lowerEntity, rendererType, true));
    system.Update(world, kFrameSeconds);
    EXPECT_EQ(feature->GetLodCountLimit(), kLowerLodCount);
}

namespace
{
constexpr uint32 kFoundFileQueryPoints = 300u;
constexpr uint64 kFoundFileLodCount = 3u;

// Writes a settings file and a preset file with values that differ from the ocean's defaults.
void WriteFoundOceanFiles(const std::filesystem::path& settingsPath, const std::filesystem::path& presetPath)
{
    OceanSettingsAsset settings;
    settings.Kind = OceanSettingsKind::AnimatedWavesCollision;
    settings.AnimatedWavesCollision.MaximumQueryPoints = kFoundFileQueryPoints;
    ASSERT_TRUE(settings.SaveJson(settingsPath));
    OceanPresetAsset preset;
    preset.Set("Renderer.LodCount", kFoundFileLodCount);
    ASSERT_TRUE(preset.SaveJson(presetPath));
}

// Binds the two files to a water entity. The water holds the files' values when the loads end, and no load is
// reported as failed.
void ExpectFoundOceanFilesReachTheWater(const GUID& settingsGuid, const GUID& presetGuid)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle rendererEntity = world.CreateEntity();
    Components::OceanRenderer renderer{};
    renderer.AnimatedWavesCollisionSettings.Set(settingsGuid);
    world.AddComponentImmediate(rendererEntity, renderer);
    Components::OceanPresetBinding binding{};
    binding.Preset.Set(presetGuid);
    world.AddComponentImmediate(rendererEntity, binding);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature->GetCollisionProvider());

    // Wait for the two loads that the update started, then let the ocean take them.
    assets.LoadAssetAsync(settingsGuid).get();
    assets.LoadAssetAsync(presetGuid).get();
    for (int update = 0; update < 8; ++update)
        system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(provider.GetMaxQueryPoints(), kFoundFileQueryPoints);
    EXPECT_EQ(feature->GetLodCountLimit(), kFoundFileLodCount);
    Logger::Log::Flush();
    for (const std::string& line : warnings)
        EXPECT_EQ(line.find("did not load"), std::string::npos) << line;
}
} // namespace

// An ocean settings file and a preset file that are registered by path, as the Editor registers a new file,
// reach the water.
TEST_F(OceanSettingsFileNoticeTest, OceanFilesRegisteredByPathReachTheWater)
{
    const std::filesystem::path folder = s_Workspace / "RegisteredByPath";
    std::filesystem::create_directories(folder);
    RegisterOceanAsset(folder, folder / "None.oceansettings", "registeredbypath");
    const std::filesystem::path settingsPath = folder / "Collision.oceansettings";
    const std::filesystem::path presetPath = folder / "Renderer.oceanpreset";
    WriteFoundOceanFiles(settingsPath, presetPath);
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    const Result<GUID, AssetError> settingsGuid = registry.RegisterAssetByPath(settingsPath);
    const Result<GUID, AssetError> presetGuid = registry.RegisterAssetByPath(presetPath);
    ASSERT_TRUE(settingsGuid.IsOk());
    ASSERT_TRUE(presetGuid.IsOk());
    ExpectFoundOceanFilesReachTheWater(settingsGuid.Value(), presetGuid.Value());
}

namespace
{
struct alignas(OceanExtractionSystem) OceanExtractionSystemStorage
{
    std::array<std::byte, sizeof(OceanExtractionSystem)> Bytes;
};

// Destroys the system on the first event and fills its storage with a known byte. The dispatcher
// calls listeners before callbacks, so the system's handlers run after the system is destroyed.
class DestroySystemOnAssetEvent final : public IAssetEventListener
{
public:
    static constexpr std::byte kFill{0xAB};

    DestroySystemOnAssetEvent(OceanExtractionSystemStorage& storage, OceanExtractionSystem* system)
        : m_Storage(storage), m_System(system)
    {
    }

    void OnAssetEvent(const AssetEvent&) override
    {
        if (!m_System)
            return;
        m_System->~OceanExtractionSystem();
        m_System = nullptr;
        m_Storage.Bytes.fill(kFill);
    }

    bool DestroyedTheSystem() const { return m_System == nullptr; }

private:
    OceanExtractionSystemStorage& m_Storage;
    OceanExtractionSystem* m_System;
};
} // namespace

// A file notice handler can run after the system that subscribed it is destroyed. It then writes
// nothing into the memory the system used.
TEST_F(OceanSettingsFileNoticeTest, AFileNoticeAfterTheSystemIsDestroyedWritesNothingIntoIt)
{
    AssetEventDispatcher& dispatcher = EngineCore::GetInstance().GetAssetManager().GetEventDispatcher();
    Engine::Renderer::RenderServices rs;
    for (const AssetType type : {AssetType::OceanSettings, AssetType::OceanPreset, AssetType::OceanDepthCache})
    {
        auto storage = std::make_unique<OceanExtractionSystemStorage>();
        DestroySystemOnAssetEvent listener(*storage, new (storage->Bytes.data()) OceanExtractionSystem(&rs));
        // The callbacks, the system's handlers among them, must run after the listener destroyed the system.
        bool callbacksRanAfterTheListener = false;
        const uint32 probe = dispatcher.AddCallback([&](const AssetEvent&) { callbacksRanAfterTheListener = listener.DestroyedTheSystem(); });
        dispatcher.AddListener(&listener);
        dispatcher.DispatchEvent(AssetEvents::AssetModified(GUID::Generate(), type, "ocean-notice-lifetime"));
        dispatcher.RemoveListener(&listener);
        dispatcher.RemoveCallback(probe);
        ASSERT_TRUE(callbacksRanAfterTheListener);
        EXPECT_TRUE(std::all_of(storage->Bytes.begin(), storage->Bytes.end(),
                                [](std::byte value) { return value == DestroySystemOnAssetEvent::kFill; }))
            << "asset type " << static_cast<int>(type);
    }
}

TEST(OceanQueryTests, OceanShadowSettingsRejectInvalidHistoryAndJitter)
{
    OceanSettingsAsset settings;
    settings.Kind = OceanSettingsKind::Shadows;
    settings.Shadows.Enabled = true;
    EXPECT_TRUE(settings.Validate());
    settings.Shadows.TemporalWeight = 1;
    EXPECT_FALSE(settings.Validate());
    settings.Shadows.TemporalWeight = 0.92f;
    settings.Shadows.HardJitterDiameter = -1;
    EXPECT_FALSE(settings.Validate());
    settings.Shadows.HardJitterDiameter = 0.6f;
    settings.Shadows.SoftChannelScale = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(settings.Validate());
}

TEST(OceanQueryTests, RingDensityFactorsScaleCellsPerTileSide)
{
    EXPECT_EQ(kDefaultOceanRingCellsPerTile, 24u);
    EXPECT_EQ(ResolveOceanRingCellsPerTile(0u, 0u), 24u);
    EXPECT_EQ(ResolveOceanRingCellsPerTile(2u, 1u), 16u);
    EXPECT_EQ(ResolveOceanRingCellsPerTile(3u, 1u), 24u);
    EXPECT_EQ(ResolveOceanRingCellsPerTile(4u, 1u), 32u);
    EXPECT_EQ(ResolveOceanRingCellsPerTile(2u, 2u), 8u);
    EXPECT_EQ(ResolveOceanRingCellsPerTile(1u, 4u), kMinOceanRingCellsPerTile);
    EXPECT_EQ(ResolveOceanRingCellsPerTile(100u, 1u), kMaxOceanRingCellsPerTile);
}

#if !defined(NDEBUG)
void SetRingCellsPerTileInQuietChild(uint32 cellsPerTile)
{
    TestUtils::SuppressCrtDialogsInDeathTestChild();
    OceanRenderFeature feature;
    feature.SetRingCellsPerTile(cellsPerTile);
}

// The shader's morph band and the mesh build assume an even count in [8, 64].
TEST(OceanQueryTests, RingCellsPerTileOutsideTheResolvedRangeStopsAtTheSetter)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    for (const uint32 cellsPerTile : {6u, 17u, 66u})
    {
        SCOPED_TRACE(::testing::Message() << "cells per tile=" << cellsPerTile);
        EXPECT_DEATH(SetRingCellsPerTileInQuietChild(cellsPerTile), "ResolveOceanRingCellsPerTile");
    }
    for (const uint32 cellsPerTile : {0u, kMinOceanRingCellsPerTile, kDefaultOceanRingCellsPerTile, kMaxOceanRingCellsPerTile})
    {
        OceanRenderFeature feature;
        feature.SetRingCellsPerTile(cellsPerTile);
    }
}
#endif

TEST(OceanQueryTests, RingMeshAtTheDefaultDensityIsOneBoundedDrawAtEveryHeight)
{
    // One mesh serves every camera height; the vertex stage scales it. 16 tiles
    // in LOD 0 plus 12 per coarser ring, each at most (cells + 2)^2 vertices.
    constexpr size_t kPatchCount = 16u + 12u * 7u;
    const size_t cells = kDefaultOceanRingCellsPerTile;
    const OceanRingMesh mesh = BuildOceanRingMesh(kDefaultOceanRingCellsPerTile);
    const size_t vertexCount = mesh.Vertices.size();
    EXPECT_LE(vertexCount, kPatchCount * (cells + 2u) * (cells + 2u));
    EXPECT_LE(mesh.Indices.size(), kPatchCount * (cells + 1u) * (cells + 1u) * 6u);
    EXPECT_LE(mesh.Indices.size(), 375000u);
    EXPECT_TRUE(std::all_of(mesh.Indices.begin(), mesh.Indices.end(),
                            [vertexCount](uint32 index) { return index < vertexCount; }));
}

TEST(OceanQueryTests, RingDrawKeepsTheHorizonAndUnboundedWaves)
{
    using namespace Mathematics;
    const OceanRingIndexCounts counts = BuildOceanRingMesh(kDefaultOceanRingCellsPerTile).IndexCounts;
    const Vector3 eye(0.0f, 36.0f, 0.0f);
    const Matrix4x4 projection = Matrix4x4::PerspectiveReverseZ(ToRadians(42.0f), 16.0f / 9.0f, 0.5f, 600.0f);
    Rendering::CameraData camera{};
    camera.viewProjRel = projection * Matrix4x4::LookAt(eye, eye + Vector3(0.0f, 0.0f, 1.0f), Vector3(0.0f, 1.0f, 0.0f));
    OceanParamsGPU params{};
    params.RingEyeY = eye.y;
    params.FFTCascadeCount = 16u;
    EXPECT_EQ(OceanRingIndexCount(counts, params, camera), counts.back());

    camera.viewProjRel = projection * Matrix4x4::LookAt(eye, eye + Vector3(0.0f, -1.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f));
    const uint32 shortened = OceanRingIndexCount(counts, params, camera);
    ASSERT_LT(shortened, counts.back());
    uint64 requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        EXPECT_EQ(OceanRingIndexCount(counts, params, camera), shortened);
        requests = scope.Count();
    }
    EXPECT_EQ(requests, 0u);

    params.FFTCascadeCount = 0u;
    EXPECT_EQ(OceanRingIndexCount(counts, params, camera), counts.back());
    params.FFTCascadeCount = 16u;
    params.DynWavesHorizontalDisplacement = 1.0f;
    params.DynamicWavesAvailable = 1u;
    EXPECT_EQ(OceanRingIndexCount(counts, params, camera), counts.back());
    params.DynamicWavesAvailable = 0u;
    EXPECT_EQ(OceanRingIndexCount(counts, params, camera), shortened);
    params.MaxHorizontalDisplacement = 5000.0f;
    EXPECT_EQ(OceanRingIndexCount(counts, params, camera), counts.back());
}

TEST(OceanQueryTests, OceanSetupValidationReportsAndFixesUnsafeRanges)
{
    Components::OceanRenderer renderer{};
    Components::OceanSurface surface{};
    renderer.QualityOverride = 99u;
    renderer.LodCount = 0u;
    renderer.GeometryDownSampleFactor = 0u;
    renderer.MaxCollisionQueryCount = 0u;
    surface.IorWater = 0.0f;
    surface.DepthFogStartDistance = 5.0f;
    surface.DepthFogEndDistance = 2.0f;
    OceanInputFrameStats stats{};
    stats.DroppedFoamInputs = 2u;

    const auto before = OceanSetupValidator::Validate(renderer, surface, nullptr, nullptr,
                                                       nullptr, nullptr, &stats);
    EXPECT_GE(before.size(), 6u);
    EXPECT_GT(OceanSetupValidator::ApplyAutomaticFixes(renderer, surface), 0u);
    EXPECT_EQ(renderer.QualityOverride, 2u);
    EXPECT_EQ(renderer.LodCount, 1u);
    EXPECT_EQ(renderer.GeometryDownSampleFactor, 1u);
    EXPECT_EQ(renderer.MaxCollisionQueryCount, 1u);
    EXPECT_FLOAT_EQ(surface.IorWater, 1.333f);
    EXPECT_FLOAT_EQ(surface.DepthFogEndDistance, 5.0f);

    stats.DroppedFoamInputs = 0u;
    const auto after = OceanSetupValidator::Validate(renderer, surface, nullptr, nullptr,
                                                      nullptr, nullptr, &stats);
    EXPECT_TRUE(after.empty());
}

// A polygon water body confines surface queries to its points under the entity's world transform:
// a turn about +Y, a scale per axis and a translation. Queries 0.1 m inside each world corner pass,
// and queries 0.1 m outside fail.
TEST(OceanQueryTests, PolygonWaterBodyFootprintFollowsTheWorldTransform)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle body = world.CreateEntity();
    Components::OceanPolygonWaterBody polygon{};
    polygon.PointCount = 3u;
    polygon.PointX[0] = 0.0f;
    polygon.PointZ[0] = 0.0f;
    polygon.PointX[1] = 20.0f; // the x extent differs from the z extent, so a swap of x and z fails
    polygon.PointZ[1] = 0.0f;
    polygon.PointX[2] = 0.0f;
    polygon.PointZ[2] = 10.0f;
    world.AddComponentImmediate(body, polygon);
    Components::WorldTransform transform{};
    transform.Position.X = 100.0;
    transform.Position.Y = 4.0;
    transform.Position.Z = -50.0;
    // The turn has cosine 0.6 and sine 0.8; the scale is (2, 1, 3).
    transform.Basis = Mathematics::Matrix3x3::FromRows(Mathematics::Vector3(1.2f, 0.0f, 2.4f),
                                                       Mathematics::Vector3(0.0f, 1.0f, 0.0f),
                                                       Mathematics::Vector3(-1.6f, 0.0f, 1.8f));
    world.AddComponentImmediate(body, transform);

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);

    const Mathematics::Vector2 corners[] = {{100.0f, -50.0f}, {124.0f, -82.0f}, {124.0f, -32.0f}};
    const Mathematics::Vector2 center((corners[0].x + corners[1].x + corners[2].x) / 3.0f,
                                      (corners[0].y + corners[1].y + corners[2].y) / 3.0f);
    EXPECT_TRUE(feature->IsSurfaceQueryAllowed(center.x, center.y));
    for (const Mathematics::Vector2& corner : corners)
    {
        const Mathematics::Vector2 inward = (center - corner).Normalize() * 0.1f;
        const Mathematics::Vector2 inside = corner + inward;
        const Mathematics::Vector2 outside = corner - inward;
        EXPECT_TRUE(feature->IsSurfaceQueryAllowed(inside.x, inside.y)) << corner.x << ", " << corner.y;
        EXPECT_FALSE(feature->IsSurfaceQueryAllowed(outside.x, outside.y)) << corner.x << ", " << corner.y;
    }
}

// A surface-confining spline ribbon follows its samples under the entity's world transform:
// the same turn, scale and translation. The local line (0, 0, 0) to (20, 0, 10) becomes the
// world line (100, -50) to (148, -64); points 1 m inside the 2 m half-width and the ends pass.
TEST(OceanQueryTests, SplineRibbonFollowsTheWorldTransform)
{
    const bool ownsService = !SplineECS::SplineService::IsInitialized();
    if (ownsService)
        SplineECS::SplineService::Initialize();
    auto& service = SplineECS::SplineService::Get();
    const SplineECS::SplineHandle handle = service.CreateSpline(Spline::SplineType::Linear, false);
    service.GetSplineData(handle)->AddPoint({0.0f, 0.0f, 0.0f});
    service.GetSplineData(handle)->AddPoint({20.0f, 0.0f, 10.0f});
    service.RebuildCache(handle);

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle ribbon = world.CreateEntity();
    Components::OceanSplineInput input{};
    input.Width = 2.0f;
    input.ConfineSurface = true;
    world.AddComponentImmediate(ribbon, input);
    Components::SplineComponent spline{};
    spline.SplineDataIndex = handle.Index();
    spline.SplineDataGeneration = handle.Generation();
    world.AddComponentImmediate(ribbon, spline);
    Components::WorldTransform transform{};
    transform.Position.X = 100.0;
    transform.Position.Y = 4.0;
    transform.Position.Z = -50.0;
    // The turn has cosine 0.6 and sine 0.8; the scale is (2, 1, 3).
    transform.Basis = Mathematics::Matrix3x3::FromRows(Mathematics::Vector3(1.2f, 0.0f, 2.4f),
                                                       Mathematics::Vector3(0.0f, 1.0f, 0.0f),
                                                       Mathematics::Vector3(-1.6f, 0.0f, 1.8f));
    world.AddComponentImmediate(ribbon, transform);

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    service.DestroySpline(handle);
    if (ownsService)
        SplineECS::SplineService::Shutdown();
    auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    const OceanSplineRaster& raster = feature->GetSplineRaster();

    const Mathematics::Vector2 start(100.0f, -50.0f);
    const Mathematics::Vector2 along(0.96f, -0.28f); // the world line has length 50
    const Mathematics::Vector2 across(0.28f, 0.96f);
    for (const float distance : {12.5f, 25.0f, 37.5f})
    {
        const Mathematics::Vector2 center = start + along * distance;
        for (const float side : {-1.0f, 1.0f})
        {
            const Mathematics::Vector2 inside = center + across * side;
            const Mathematics::Vector2 outside = center + across * (3.0f * side);
            EXPECT_TRUE(raster.Contains(inside.x, inside.y)) << inside.x << ", " << inside.y;
            EXPECT_FALSE(raster.Contains(outside.x, outside.y)) << outside.x << ", " << outside.y;
        }
    }
    EXPECT_TRUE(raster.Contains(start.x + along.x, start.y + along.y));
    EXPECT_FALSE(raster.Contains(start.x - along.x, start.y - along.y));
    const Mathematics::Vector2 end = start + along * 50.0f;
    EXPECT_TRUE(raster.Contains(end.x - along.x, end.y - along.y));
    EXPECT_FALSE(raster.Contains(end.x + along.x, end.y + along.y));

    // Each end of the ribbon is square to the world tangent. A tangent turned by 10 degrees moves
    // an end by 0.26 m at 1.5 m from the center line, so a point 0.1 m from the end changes side.
    const Mathematics::Vector3 worldLine = transform.Basis.Transform(Mathematics::Vector3(20.0f, 0.0f, 10.0f));
    const Mathematics::Vector2 tangent = Mathematics::Vector2(worldLine.x, worldLine.z).Normalize();
    const Mathematics::Vector2 normal(-tangent.y, tangent.x);
    for (const float side : {-1.5f, 1.5f})
    {
        const Mathematics::Vector2 startSide = start + normal * side;
        const Mathematics::Vector2 endSide = end + normal * side;
        for (const Mathematics::Vector2& inside : {startSide + tangent * 0.1f, endSide - tangent * 0.1f})
            EXPECT_TRUE(raster.Contains(inside.x, inside.y)) << inside.x << ", " << inside.y;
        for (const Mathematics::Vector2& outside : {startSide - tangent * 0.1f, endSide + tangent * 0.1f})
            EXPECT_FALSE(raster.Contains(outside.x, outside.y)) << outside.x << ", " << outside.y;
    }
}

// With no underwater volume the underwater look follows the sea level, unless every body that confines
// the surface is hidden. An ocean that no body confines is drawn everywhere, whatever `Drawn` says.
TEST(OceanQueryTests, EveryConfiningWaterBodyHiddenMeansNoWaterToBeUnder)
{
    OceanRenderFeature feature;
    OceanRenderFeature::WaterBodyBox hidden{};
    hidden.HalfExtentXZ.x = 10.0f;
    hidden.HalfExtentXZ.y = 10.0f;
    hidden.Drawn = false;
    OceanRenderFeature::WaterBodyBox drawn = hidden;
    drawn.CenterXZ.x = 50.0f;
    drawn.Drawn = true;

    feature.SetWaterBodies({hidden}, false);
    EXPECT_FALSE(feature.IsEveryConfiningWaterBodyHidden()) << "an unbounded ocean is drawn everywhere";
    feature.SetWaterBodies({}, true);
    EXPECT_FALSE(feature.IsEveryConfiningWaterBodyHidden()) << "no body is hidden";
    feature.SetWaterBodies({hidden, hidden}, true);
    EXPECT_TRUE(feature.IsEveryConfiningWaterBodyHidden());
    feature.SetWaterBodies({hidden, drawn}, true);
    EXPECT_FALSE(feature.IsEveryConfiningWaterBodyHidden()) << "one drawn body keeps the water";
    OceanRenderFeature::WaterBodyPolygon drawnPolygon{};
    feature.SetWaterBodies({hidden}, true);
    feature.SetWaterBodyPolygons({drawnPolygon});
    EXPECT_FALSE(feature.IsEveryConfiningWaterBodyHidden()) << "a drawn polygon body keeps the water";
    OceanRenderFeature::WaterBodyPolygon hiddenPolygon{};
    hiddenPolygon.Drawn = false;
    feature.SetWaterBodies({}, true);
    feature.SetWaterBodyPolygons({hiddenPolygon});
    EXPECT_TRUE(feature.IsEveryConfiningWaterBodyHidden()) << "a hidden polygon body alone";
}

// A collision data asset whose load waits at a gate before it parses.
class HeldCollisionAsset final : public DataAsset<OceanFFTCollisionAsset>
{
  public:
    HeldCollisionAsset(const GUID& guid, const std::filesystem::path& path, std::shared_future<void> gate)
        : DataAsset<OceanFFTCollisionAsset>(guid, path), m_Gate(std::move(gate))
    {
    }

    bool Load() override
    {
        m_Gate.wait();
        return DataAsset<OceanFFTCollisionAsset>::Load();
    }

    bool LoadFromData(std::span<const uint8> data) override
    {
        m_Gate.wait();
        return DataAsset<OceanFFTCollisionAsset>::LoadFromData(data);
    }

  private:
    std::shared_future<void> m_Gate;
};

// The collision data's load is held in its decode. The updates that ask for it do not wait: the provider has no
// collision data and one load is in flight. The update after the release gives the provider the loaded data. A
// watchdog releases the gate after 3 s, so an update that waits for the load fails its time check.
TEST_F(OceanSettingsFileNoticeTest, ACollisionLoadHeldInItsDecodeDoesNotHoldTheUpdate)
{
    const std::filesystem::path folder = s_Workspace / "OceanCollision";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Sea.oceanfft";
    OceanFFTCollisionAssetDesc desc{};
    desc.Resolution = 8u;
    desc.FrameCount = 4u;
    desc.TimeResolution = 0.25f;
    desc.LoopPeriod = 1.0f;
    desc.LoopLength = 8.0f;
    desc.SmallestWavelength = 1.0f;
    desc.SpatialResolution = 1.0f;
    desc.SpectrumHash = 0x12345678u;
    float32 period = desc.LoopLength;
    OceanFFTCollisionAsset baked;
    ASSERT_TRUE(BakeOceanFFTCollision(desc, &SamplePeriodicCollision, &period, baked));
    ASSERT_TRUE(baked.SaveBinary(path));

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    AssetTypeRegistry& types = assets.GetRegistry().GetTypeRegistry();
    AssetTypeRegistration engineRegistration;
    ASSERT_TRUE(types.TryGetAssetTypeRegistration(AssetType::OceanFFTCollision, engineRegistration));
    std::promise<void> release;
    std::atomic<bool> released{false};
    const std::shared_future<void> gate = release.get_future().share();
    const auto releaseOnce = [&] {
        if (!released.exchange(true))
            release.set_value();
    };
    std::thread watchdog([&] {
        if (gate.wait_for(std::chrono::seconds(3)) != std::future_status::ready)
            releaseOnce();
    });
    AssetTypeRegistration held = engineRegistration;
    held.factory = [gate](const AssetMetadata& metadata) -> SharedPtr<Asset> {
        return std::make_shared<HeldCollisionAsset>(metadata.Guid, metadata.Path, gate);
    };
    types.UnregisterAssetType(AssetType::OceanFFTCollision);
    EXPECT_TRUE(types.RegisterAssetType(held));
    const GUID guid = RegisterOceanAsset(folder, path, "oceancollision");

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    Components::OceanRenderer renderer{};
    renderer.FFTCollisionAsset.Set(guid);
    world.AddComponentImmediate(world.CreateEntity(), renderer);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    const auto start = std::chrono::steady_clock::now();
    system.Update(world, 1.0f / 60.0f);
    system.Update(world, 1.0f / 60.0f);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
    auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature->GetCollisionProvider());
    EXPECT_EQ(provider.GetBakedFFTAsset(), nullptr);
    EXPECT_EQ(feature->GetInputStats().AssetLoadsInFlight, 1u);

    releaseOnce();
    watchdog.join();
    EXPECT_NE(assets.LoadAssetAsync(guid).get(), nullptr);
    system.Update(world, 1.0f / 60.0f);
    const std::shared_ptr<const OceanFFTCollisionAsset> loaded = provider.GetBakedFFTAsset();
    ASSERT_NE(loaded, nullptr);
    EXPECT_TRUE(loaded->IsCompatible(desc.SpectrumHash));
    types.UnregisterAssetType(AssetType::OceanFFTCollision);
    EXPECT_TRUE(types.RegisterAssetType(engineRegistration));
}

// An ocean asset field that names an asset of another type logs one warning that names the cause and the fix,
// and the ocean uses no data from that asset.
TEST_F(OceanSettingsFileNoticeTest, AnAssetOfAnotherTypeInAnOceanFieldLogsOneWarningWithTheFix)
{
    const std::filesystem::path folder = s_Workspace / "OceanOtherType";
    std::filesystem::create_directories(folder);
    const std::filesystem::path path = folder / "Collision.oceansettings";
    OceanSettingsAsset settings;
    settings.Kind = OceanSettingsKind::AnimatedWavesCollision;
    ASSERT_TRUE(settings.SaveJson(path));
    const GUID guid = RegisterOceanAsset(folder, path, "oceanothertype");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    Components::OceanRenderer renderer{};
    renderer.FFTCollisionAsset.Set(guid);
    world.AddComponentImmediate(world.CreateEntity(), renderer);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        system.Update(world, 1.0f / 60.0f);
        ASSERT_NE(EngineCore::GetInstance().GetAssetManager().LoadAssetAsync(guid).get(), nullptr);
        for (int update = 0; update < 4; ++update)
            system.Update(world, 1.0f / 60.0f);
        Logger::Log::Flush();
    }
    const std::string expected = "Ocean FFT collision " + guid.ToString() +
                                 " names an asset of another type; choose a file of this type in the field";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, expected), 1u);
    auto& provider =
        static_cast<OceanFeatureCollisionProvider&>(rs.GetFeature<OceanRenderFeature>()->GetCollisionProvider());
    EXPECT_EQ(provider.GetBakedFFTAsset(), nullptr);
}

namespace
{
// Updates until the ocean has taken every load it asked for, and gives false after five seconds.
bool UpdateUntilLoadsAreTaken(OceanExtractionSystem& system, ECS::World& world, const OceanRenderFeature& feature)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do
    {
        system.Update(world, 1.0f / 60.0f);
        if (feature.GetInputStats().AssetLoadsInFlight == 0u)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

// A wave spectrum file with a chop of 0.5, and `notes` more keys that the ocean does not read.
std::string WaveSpectrumJson(int notes)
{
    std::string text = "{\"Chop\": 0.5";
    for (int note = 0; note < notes; ++note)
        text += ", \"Note" + std::to_string(note) + "\": \"a key that the ocean does not read, longer than a short string\"";
    return text + "}";
}

// The heap requests of one steady update of an ocean whose renderer and one water body use the spectrum `guid`.
uint64_t SteadyUpdateHeapRequests(const GUID& guid)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    Components::OceanRenderer renderer{};
    renderer.SpectrumAsset.Set(guid);
    world.AddComponentImmediate(world.CreateEntity(), renderer);
    const ECS::EntityHandle body = world.CreateEntity();
    Components::OceanWaterBody water{};
    water.LocalSpectrumAsset.Set(guid);
    world.AddComponentImmediate(body, water);
    world.AddComponentImmediate(body, Components::WorldTransform{});
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const auto* feature = rs.GetFeature<OceanRenderFeature>();
    EXPECT_NE(feature, nullptr);
    if (!feature)
        return 0;
    EXPECT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    system.Update(world, 1.0f / 60.0f);
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    system.Update(world, 1.0f / 60.0f);
    return scope.Count();
}
} // namespace

// A steady update parses no wave spectrum: its heap requests do not grow with the length of the spectrum file. The
// spectrum is parsed when it loads, with no warning.
TEST_F(OceanSettingsFileNoticeTest, ASteadyUpdateParsesNoWaveSpectrum)
{
    const std::filesystem::path folder = s_Workspace / "OceanSpectra";
    std::filesystem::create_directories(folder);
    std::ofstream(folder / "Short.oceanspectrum", std::ios::trunc) << WaveSpectrumJson(0);
    std::ofstream(folder / "Long.oceanspectrum", std::ios::trunc) << WaveSpectrumJson(64);
    const GUID shortGuid = RegisterOceanAsset(folder, folder / "Short.oceanspectrum", "oceanspectra");
    const GUID longGuid =
        EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(folder / "Long.oceanspectrum", "oceanspectra");
    ASSERT_FALSE(shortGuid.IsNull());
    ASSERT_FALSE(longGuid.IsNull());

    std::vector<std::string> lines;
    uint64_t without = 0;
    uint64_t shortFile = 0;
    uint64_t longFile = 0;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        without = SteadyUpdateHeapRequests(GUID{});
        shortFile = SteadyUpdateHeapRequests(shortGuid);
        longFile = SteadyUpdateHeapRequests(longGuid);
        Logger::Log::Flush();
    }
    RecordProperty("HeapRequestsWithoutSpectrum", static_cast<int>(without));
    RecordProperty("HeapRequestsShortSpectrum", static_cast<int>(shortFile));
    RecordProperty("HeapRequestsLongSpectrum", static_cast<int>(longFile));
    EXPECT_EQ(longFile, shortFile);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Ocean wave spectrum"), 0u);
}

namespace
{
// Adds an entity with the input at the origin; with no input given, a default TInput.
template <typename TInput>
ECS::EntityHandle AddOceanInput(ECS::World& world, const TInput& input = TInput{})
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, input);
    world.AddComponentImmediate(entity, Components::WorldTransform{});
    return entity;
}
} // namespace

namespace
{
// Writes a picture of one color, in the way an Editor save does.
void SaveOnePixelColor(const std::filesystem::path& path, uint8_t red, uint8_t green)
{
    constexpr uint32_t kExtent = 8u;
    std::vector<uint8_t> rgba;
    for (uint32_t texel = 0; texel < kExtent * kExtent; ++texel)
        rgba.insert(rgba.end(), {red, green, 0u, 255u});
    ExpectedAssetWrite write = EngineCore::GetInstance().GetAssetManager().ExpectWrite(path);
    EXPECT_TRUE(Image::WritePngFile(path, rgba, kExtent, kExtent));
    write.Report(path);
}

// A headless sea with one flow map and one wave mask at the origin, both from the picture `guid`. A null id gives the
// same world, and the sea has neither.
struct SeaWithPictures
{
    explicit SeaWithPictures(const GUID& guid)
    {
        Feature.SetDeterministicCpuOnly(true);
        World.AddComponentImmediate(World.CreateEntity(), Components::OceanSurface{});
        Components::OceanFlowMapSource flowMap{};
        flowMap.FlowMap.Set(guid);
        flowMap.Strength = 3.0f;
        AddOceanInput(World, flowMap);
        Components::OceanWaveMaskTextureSource waveMask{};
        waveMask.WaveMaskMap.Set(guid);
        AddOceanInput(World, waveMask);
        EXPECT_TRUE(UpdateUntilLoadsAreTaken(System, World, Feature));
        // Both inputs read one picture. A load that ends between the two reaches the first one in the next update.
        System.Update(World, 1.0f / 60.0f);
    }

    ECS::World World;
    OceanRenderFeature Feature;
    OceanExtractionSystem System{nullptr, &Feature};
};

// The heap requests of `updates` steady updates.
uint64_t HeapRequestsOf(SeaWithPictures& sea, int updates)
{
    sea.System.Update(sea.World, 1.0f / 60.0f);
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    for (int update = 0; update < updates; ++update)
        sea.System.Update(sea.World, 1.0f / 60.0f);
    return scope.Count();
}
} // namespace

// The ocean reads a flow map and a wave mask on the CPU. It converts each picture once, when the picture lands: a steady
// update with both makes no more heap requests than one without them.
TEST_F(OceanSettingsFileNoticeTest, ASteadyUpdateConvertsNoFlowMapAndNoWaveMask)
{
    const std::filesystem::path folder = s_Workspace / "OceanPictures";
    std::filesystem::create_directories(folder);
    SaveOnePixelColor(folder / "Current.png", 255u, 0u);
    const GUID guid = RegisterOceanAsset(folder, folder / "Current.png", "oceanpictures");
    ASSERT_FALSE(guid.IsNull());

    constexpr int kUpdates = 100;
    SeaWithPictures without{GUID{}};
    SeaWithPictures with{guid};
    const uint64_t withoutPictures = HeapRequestsOf(without, kUpdates);
    const uint64_t withPictures = HeapRequestsOf(with, kUpdates);
    RecordProperty("HeapRequestsWithoutPictures", static_cast<int>(withoutPictures));
    RecordProperty("HeapRequestsWithPictures", static_cast<int>(withPictures));
    EXPECT_EQ(withPictures, withoutPictures);

    // Red 1 and green 0 give a current of +3 and -3 m/s, full wave weight and no chop.
    const OceanCurrentSample current = with.Feature.SampleFlow({0.0, 0.0, 0.0});
    EXPECT_TRUE(current.TextureFlowMapContributes);
    EXPECT_NEAR(current.FlowX, 3.0f, 1e-4f);
    EXPECT_NEAR(current.FlowZ, -3.0f, 1e-4f);
    const OceanSurfaceSample surface = with.Feature.SampleSurface({0.0, 0.0, 0.0});
    EXPECT_TRUE(surface.TextureWaveMaskContributes);
    EXPECT_NEAR(surface.WaveWeight, 1.0f, 1e-4f);
    EXPECT_NEAR(surface.WaveChop, 0.0f, 1e-4f);
    EXPECT_FALSE(without.Feature.SampleFlow({0.0, 0.0, 0.0}).TextureFlowMapContributes);
}

// A flow map and a wave mask that change on the disk while the ocean uses them reach it through the asset manager's
// reload.
TEST_F(OceanSettingsFileNoticeTest, APictureSavedWhileTheOceanUsesItReachesTheOceanThroughTheReload)
{
    const std::filesystem::path folder = s_Workspace / "OceanSavedPictures";
    std::filesystem::create_directories(folder);
    SaveOnePixelColor(folder / "Current.png", 255u, 0u);
    const GUID guid = RegisterOceanAsset(folder, folder / "Current.png", "oceansavedpictures");
    ASSERT_FALSE(guid.IsNull());
    SeaWithPictures sea{guid};
    ASSERT_NEAR(sea.Feature.SampleFlow({0.0, 0.0, 0.0}).FlowX, 3.0f, 1e-4f);

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.SetHotReloadEnabled(true);
    SaveOnePixelColor(folder / "Current.png", 0u, 255u);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    OceanCurrentSample current{};
    do
    {
        assets.Update();
        sea.System.Update(sea.World, 1.0f / 60.0f);
        current = sea.Feature.SampleFlow({0.0, 0.0, 0.0});
    } while (current.FlowX > 0.0f && std::chrono::steady_clock::now() < deadline);
    assets.SetHotReloadEnabled(false);

    EXPECT_NEAR(current.FlowX, -3.0f, 1e-4f);
    EXPECT_NEAR(current.FlowZ, 3.0f, 1e-4f);
    const OceanSurfaceSample surface = sea.Feature.SampleSurface({0.0, 0.0, 0.0});
    EXPECT_NEAR(surface.WaveWeight, 0.0f, 1e-4f);
    EXPECT_NEAR(surface.WaveChop, 1.0f, 1e-4f);
}

// A water query reads the current of a flow map in each format that its import keeps in memory. With no import setting,
// a picture that no material uses stays uncompressed, and an HDR picture becomes BC6H.
TEST_F(OceanSettingsFileNoticeTest, AWaterQueryReadsAFlowMapInEachFormatOfItsImport)
{
    if (!IsTextureCookEncoderAvailable())
        GTEST_SKIP() << "this build has no encoder for block-compressed textures";
    struct FlowMapImport
    {
        const char* File;
        const char* Compression;
        TextureFormat Format;
        float32 Green;
    };
    // The byte 128 of a PNG is 0.216 where the import keeps sRGB colors, and 0.502 where it keeps plain numbers.
    constexpr std::array kImports = {
        FlowMapImport{"Default.png", nullptr, TextureFormat::RGBA8, 0.216f},
        FlowMapImport{"Default.hdr", nullptr, TextureFormat::BC6H, 0.5f},
        FlowMapImport{"Uncompressed.hdr", "none", TextureFormat::RGBA32F, 0.5f},
        FlowMapImport{"Bc7.png", "bc7", TextureFormat::BC7, 0.216f},
        FlowMapImport{"Bc5.png", "bc5", TextureFormat::BC5, 0.502f},
        FlowMapImport{"Bc4.png", "bc4", TextureFormat::BC4, 0.0f},
    };
    // A Radiance picture of 8 by 8 texels with red 1 and green 0.5.
    std::string radiance = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 8 +X 8\n";
    for (int texel = 0; texel < 64; ++texel)
        radiance.append("\x80\x40\x00\x81", 4);

    // A source shaped as a project: only a source with a store keeps import settings and cooks its textures.
    AssetSourceDesc project;
    project.Alias = "oceanpictureformats";
    project.Root = s_Workspace / "OceanPictureFormats" / "Assets";
    project.AuthoritativeDbFile = s_Workspace / "OceanPictureFormats" / "AssetDatabase.assetdb";
    project.CacheRoot = s_Workspace / "OceanPictureFormats" / "Derived" / "AssetDatabase";
    std::filesystem::create_directories(project.Root);
    for (const FlowMapImport& import : kImports)
    {
        const std::filesystem::path path = project.Root / import.File;
        if (path.extension() == ".hdr")
            std::ofstream(path, std::ios::binary) << radiance;
        else
            SaveOnePixelColor(path, 255u, 128u);
    }
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ASSERT_TRUE(assets.RegisterSource(project));
    assets.WaitForStartupScan(project.Alias);

    // A device that samples block-compressed textures sets this target; the test has no device.
    const TextureGpuTranscodeTarget previousTarget = TextureAsset::GetGpuTranscodeTarget();
    TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget::BC7);
    for (const FlowMapImport& import : kImports)
    {
        SCOPED_TRACE(import.File);
        const std::filesystem::path path = project.Root / import.File;
        if (import.Compression)
            EXPECT_TRUE(assets.GetRegistry().SetMetaValue(path, kTextureCompressionMetaKey, import.Compression));
        const GUID guid = assets.ResolveAssetGuid(path, project.Alias);
        const SeaWithPictures sea{guid};
        const auto texture = std::dynamic_pointer_cast<TextureAsset>(assets.GetAsset(guid));
        ASSERT_TRUE(texture);
        EXPECT_EQ(static_cast<int>(texture->GetFormat()), static_cast<int>(import.Format));

        // Block compression can move a value by a small step.
        const OceanCurrentSample current = sea.Feature.SampleFlow({0.0, 0.0, 0.0});
        EXPECT_NEAR(current.FlowX, 3.0f, 0.1f);
        EXPECT_NEAR(current.FlowZ, (import.Green - 0.5f) * 6.0f, 0.1f);
        const OceanSurfaceSample surface = sea.Feature.SampleSurface({0.0, 0.0, 0.0});
        EXPECT_NEAR(surface.WaveWeight, 1.0f, 0.02f);
        EXPECT_NEAR(surface.WaveChop, import.Green, 0.02f);
    }
    TextureAsset::SetGpuTranscodeTarget(previousTarget);
}

// The kept input lists start empty in each update: an update after the inputs leave the world holds none of them.
// The test reads thirteen lists through their stats; the saved depth caches have no stat.
TEST_F(OceanSettingsFileNoticeTest, AnUpdateHoldsNoInputOfTheUpdateBefore)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    // The polygon body fills the flow, wave mask and clip polygon lists; its flow turns on the flow inputs.
    Components::OceanPolygonWaterBody polygonBody{};
    polygonBody.Flow = true;
    polygonBody.WaveOverride = true;
    // A texture source asks the engine's asset manager for its texture, so the test runs in this fixture.
    Components::OceanFlowMapSource flowMap{};
    flowMap.FlowMap.Set(GUID::Generate());
    Components::OceanWaveMaskTextureSource waveMask{};
    waveMask.WaveMaskMap.Set(GUID::Generate());
    const ECS::EntityHandle inputs[] = {
        AddOceanInput<Components::OceanSeabed>(world),
        AddOceanInput<Components::OceanAnimatedWaveInput>(world),
        AddOceanInput<Components::OceanDepthInput>(world),
        AddOceanInput<Components::OceanFlowInput>(world),
        AddOceanInput<Components::OceanClipInput>(world),
        AddOceanInput<Components::OceanAlbedoInput>(world),
        AddOceanInput<Components::OceanDynamicWaveInput>(world),
        AddOceanInput<Components::OceanFoamInput>(world),
        AddOceanInput(world, polygonBody),
        AddOceanInput(world, flowMap),
        AddOceanInput(world, waveMask),
    };

    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const auto* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    const OceanInputFrameStats filled = feature->GetInputStats();
    EXPECT_GT(filled.Seabeds, 0u);
    EXPECT_GT(filled.WaveMaskSources, 0u);
    EXPECT_GT(filled.DepthContributors, 0u);
    EXPECT_GT(filled.FlowSources, 0u);
    EXPECT_GT(filled.FlowPolygons, 0u);
    EXPECT_GT(filled.FlowMapSources, 0u);
    EXPECT_GT(filled.WaveMaskPolygons, 0u);
    EXPECT_GT(filled.WaveMaskTextureSources, 0u);
    EXPECT_GT(filled.ClipSources, 0u);
    EXPECT_GT(filled.ClipPolygons, 0u);
    EXPECT_GT(filled.AlbedoSources, 0u);
    EXPECT_GT(filled.DynamicWaveImpulses, 0u);
    EXPECT_GT(filled.FoamInputs, 0u);

    for (const ECS::EntityHandle input : inputs)
        world.DestroyEntityImmediate(input);
    system.Update(world, 1.0f / 60.0f);
    const OceanInputFrameStats empty = feature->GetInputStats();
    EXPECT_EQ(empty.Seabeds, 0u);
    EXPECT_EQ(empty.WaveMaskSources, 0u);
    EXPECT_EQ(empty.DepthContributors, 0u);
    EXPECT_EQ(empty.FlowSources, 0u);
    EXPECT_EQ(empty.FlowPolygons, 0u);
    EXPECT_EQ(empty.FlowMapSources, 0u);
    EXPECT_EQ(empty.WaveMaskPolygons, 0u);
    EXPECT_EQ(empty.WaveMaskTextureSources, 0u);
    EXPECT_EQ(empty.ClipSources, 0u);
    EXPECT_EQ(empty.ClipPolygons, 0u);
    EXPECT_EQ(empty.AlbedoSources, 0u);
    EXPECT_EQ(empty.DynamicWaveImpulses, 0u);
    EXPECT_EQ(empty.FoamInputs, 0u);
}

namespace
{
// The chop of the renderer's spectrum `guid` once the ocean has taken its loads, beside an authored chop of 0.75.
float32 RendererSpectrumChop(const GUID& guid)
{
    ECS::World world;
    const ECS::EntityHandle surface = world.CreateEntity();
    world.AddComponentImmediate(surface, Components::OceanSurface{});
    Components::OceanWaveSpectrum authored{};
    authored.Chop = 0.75f;
    world.AddComponentImmediate(surface, authored);
    Components::OceanRenderer renderer{};
    renderer.SpectrumAsset.Set(guid);
    world.AddComponentImmediate(world.CreateEntity(), renderer);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    auto* feature = rs.GetFeature<OceanRenderFeature>();
    EXPECT_NE(feature, nullptr);
    if (!feature)
        return 0.0f;
    EXPECT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    for (int update = 0; update < 4; ++update)
        system.Update(world, 1.0f / 60.0f);
    OceanFFTParamsGPU fft{};
    feature->GetFFT().FillParams(fft);
    return fft.Chop;
}
} // namespace

// A wave spectrum file's values reach the renderer's spectrum. A file that does not parse logs one warning, and the
// renderer uses the authored spectrum. The renderer sets the wind itself, so the test reads the spectrum's chop.
TEST_F(OceanSettingsFileNoticeTest, AWaveSpectrumFileReachesTheRenderersSpectrum)
{
    const std::filesystem::path folder = s_Workspace / "OceanSpectrumValues";
    std::filesystem::create_directories(folder);
    std::ofstream(folder / "Calm.oceanspectrum", std::ios::trunc) << WaveSpectrumJson(0);
    std::ofstream(folder / "Broken.oceanspectrum", std::ios::trunc) << "{\"Chop\": 0.5,";
    const GUID calmGuid = RegisterOceanAsset(folder, folder / "Calm.oceanspectrum", "oceanspectrumvalues");
    const GUID brokenGuid = EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(
        folder / "Broken.oceanspectrum", "oceanspectrumvalues");
    ASSERT_FALSE(calmGuid.IsNull());
    ASSERT_FALSE(brokenGuid.IsNull());

    std::vector<std::string> lines;
    float32 calmChop = 0.0f;
    float32 brokenChop = 0.0f;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        calmChop = RendererSpectrumChop(calmGuid);
        brokenChop = RendererSpectrumChop(brokenGuid);
        Logger::Log::Flush();
    }
    EXPECT_FLOAT_EQ(calmChop, 0.5f);
    EXPECT_FLOAT_EQ(brokenChop, 0.75f);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Ocean wave spectrum " + calmGuid.ToString()), 0u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Ocean wave spectrum " + brokenGuid.ToString() + " did not load"),
              1u);
}

// The ocean holds only the active depth caches. A cache that leaves the active set leaves the ocean's cache and the
// asset manager's memory when it has been out of the set for longer than the hold; when it is active again, the
// ocean asks for it once.
TEST_F(OceanSettingsFileNoticeTest, ADepthCacheThatLeavesTheActiveSetIsReleased)
{
    const std::filesystem::path folder = s_Workspace / "OceanActiveDepth";
    std::filesystem::create_directories(folder);
    OceanDepthCacheAssetDesc desc{};
    desc.Width = 2;
    desc.Height = 2;
    desc.SizeX = 2.0f;
    desc.SizeZ = 2.0f;
    OceanDepthCacheAsset cache;
    ASSERT_TRUE(cache.Reset(desc, {3.0f, 3.0f, 3.0f, 3.0f}));
    ASSERT_TRUE(cache.SaveBinary(folder / "Near.oceandepth"));
    ASSERT_TRUE(cache.SaveBinary(folder / "Far.oceandepth"));
    const GUID nearGuid = RegisterOceanAsset(folder, folder / "Near.oceandepth", "oceanactivedepth");
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID farGuid = assets.ResolveAssetGuid(folder / "Far.oceandepth", "oceanactivedepth");
    ASSERT_FALSE(nearGuid.IsNull());
    ASSERT_FALSE(farGuid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    Components::OceanRenderer renderer{};
    renderer.MaxActiveDepthCaches = 1u;
    world.AddComponentImmediate(world.CreateEntity(), renderer);
    Components::OceanDepthCacheSource nearSource{};
    nearSource.CacheAsset.Set(nearGuid);
    nearSource.StreamPriority = 2u;
    const ECS::EntityHandle nearEntity = world.CreateEntity();
    world.AddComponentImmediate(nearEntity, nearSource);
    Components::OceanDepthCacheSource farSource{};
    farSource.CacheAsset.Set(farGuid);
    farSource.StreamPriority = 1u;
    world.AddComponentImmediate(world.CreateEntity(), farSource);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    EXPECT_TRUE(assets.IsAssetLoaded(nearGuid));
    EXPECT_FALSE(assets.IsAssetLoaded(farGuid));

    // Selecting the same active cache from two candidates should reuse the working list.
    system.Update(world, 1.0f / 60.0f);
    uint64_t requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        system.Update(world, 1.0f / 60.0f);
        requests = scope.Count();
    }
    EXPECT_EQ(feature->GetInputStats().SavedDepthCacheCandidates, 2u);
    RecordProperty("DepthSelectionHeapRequests", static_cast<int>(requests));
    if (Memory::Testing::kEngineAllocationsCounted)
        EXPECT_EQ(requests, 0u);

    world.GetComponentForWrite<Components::OceanDepthCacheSource>(nearEntity)->StreamPriority = 0u;
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    EXPECT_FALSE(assets.IsAssetLoaded(nearGuid));
    EXPECT_TRUE(assets.IsAssetLoaded(farGuid));

    world.GetComponentForWrite<Components::OceanDepthCacheSource>(nearEntity)->StreamPriority = 2u;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 1u);
}

// A depth cache that leaves the active set stays for the hold: active again within it, the ocean makes no request.
// Out of the set for longer than the hold, it leaves the cache and the asset manager's memory.
TEST_F(OceanSettingsFileNoticeTest, ADepthCacheUnaskedForLessThanTheHoldIsKept)
{
    const std::filesystem::path folder = s_Workspace / "OceanDepthHold";
    std::filesystem::create_directories(folder);
    OceanDepthCacheAssetDesc desc{};
    desc.Width = 2;
    desc.Height = 2;
    desc.SizeX = 2.0f;
    desc.SizeZ = 2.0f;
    OceanDepthCacheAsset saved;
    ASSERT_TRUE(saved.Reset(desc, {3.0f, 3.0f, 3.0f, 3.0f}));
    ASSERT_TRUE(saved.SaveBinary(folder / "Active.oceandepth"));
    ASSERT_TRUE(saved.SaveBinary(folder / "Held.oceandepth"));
    const GUID activeGuid = RegisterOceanAsset(folder, folder / "Active.oceandepth", "oceandepthhold");
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID heldGuid = assets.ResolveAssetGuid(folder / "Held.oceandepth", "oceandepthhold");
    ASSERT_FALSE(activeGuid.IsNull());
    ASSERT_FALSE(heldGuid.IsNull());

    // Both caches load; then a budget of one cache leaves the held cache, of the lower priority, out of the set.
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle rendererEntity = world.CreateEntity();
    world.AddComponentImmediate(rendererEntity, Components::OceanRenderer{});
    Components::OceanDepthCacheSource activeSource{};
    activeSource.CacheAsset.Set(activeGuid);
    activeSource.StreamPriority = 2u;
    world.AddComponentImmediate(world.CreateEntity(), activeSource);
    Components::OceanDepthCacheSource heldSource{};
    heldSource.CacheAsset.Set(heldGuid);
    heldSource.StreamPriority = 1u;
    const ECS::EntityHandle heldEntity = world.CreateEntity();
    world.AddComponentImmediate(heldEntity, heldSource);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    ASSERT_TRUE(assets.IsAssetLoaded(heldGuid));
    world.GetComponentForWrite<Components::OceanRenderer>(rendererEntity)->MaxActiveDepthCaches = 1u;

    // The unasked time starts at the first update after the last ask.
    const float32 hold = ReleaseHoldSeconds();
    system.Update(world, 0.0f);
    system.Update(world, hold * 0.5f);
    system.Update(world, hold * 0.4f);
    EXPECT_TRUE(assets.IsAssetLoaded(heldGuid));
    world.GetComponentForWrite<Components::OceanDepthCacheSource>(heldEntity)->StreamPriority = 3u;
    system.Update(world, 0.0f);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);

    world.GetComponentForWrite<Components::OceanDepthCacheSource>(heldEntity)->StreamPriority = 1u;
    system.Update(world, 0.0f);
    system.Update(world, hold * 0.6f);
    // The last ask starts the hold again, so the cache stays past the hold measured from the first ask.
    EXPECT_TRUE(assets.IsAssetLoaded(heldGuid));
    system.Update(world, hold * 0.6f);
    EXPECT_FALSE(assets.IsAssetLoaded(heldGuid));
    world.GetComponentForWrite<Components::OceanDepthCacheSource>(heldEntity)->StreamPriority = 3u;
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 1u);
}

namespace
{
// Writes a saved depth cache and baked FFT collision data, the two ocean files the Editor bakes.
void WriteBakedOceanFiles(const std::filesystem::path& depthPath, const std::filesystem::path& collisionPath)
{
    OceanDepthCacheAssetDesc depthDesc{};
    depthDesc.Width = 2;
    depthDesc.Height = 2;
    depthDesc.SizeX = 2.0f;
    depthDesc.SizeZ = 2.0f;
    OceanDepthCacheAsset depth;
    ASSERT_TRUE(depth.Reset(depthDesc, {3.0f, 3.0f, 3.0f, 3.0f}));
    ASSERT_TRUE(depth.SaveBinary(depthPath));
    OceanFFTCollisionAssetDesc desc{};
    desc.Resolution = 8u;
    desc.FrameCount = 4u;
    desc.TimeResolution = 0.25f;
    desc.LoopPeriod = 1.0f;
    desc.LoopLength = 8.0f;
    desc.SmallestWavelength = 1.0f;
    desc.SpatialResolution = 1.0f;
    float32 period = desc.LoopLength;
    OceanFFTCollisionAsset collision;
    ASSERT_TRUE(BakeOceanFFTCollision(desc, &SamplePeriodicCollision, &period, collision));
    ASSERT_TRUE(collision.SaveBinary(collisionPath));
}

// The registry's record of `guid` has type `type`.
void ExpectRecordType(const GUID& guid, AssetType type)
{
    AssetMetadata metadata{};
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(guid, metadata));
    EXPECT_EQ(metadata.Type, type) << metadata.Path.Shown();
}
} // namespace

// A depth cache file and an FFT collision file that a scan finds, and two that are registered by path as the
// Editor registers a bake, get records of their own types, and each reaches the water.
TEST_F(OceanSettingsFileNoticeTest, BakedOceanFilesFoundByTheRegistryAreTypedAndReachTheWater)
{
    const std::filesystem::path folder = s_Workspace / "BakedFound";
    std::filesystem::create_directories(folder);
    WriteBakedOceanFiles(folder / "Scanned.oceandepth", folder / "Scanned.oceanfft");
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID scannedDepth = RegisterOceanAsset(folder, folder / "Scanned.oceandepth", "bakedfound");
    const GUID scannedCollision = assets.ResolveAssetGuid(folder / "Scanned.oceanfft", "bakedfound");
    WriteBakedOceanFiles(folder / "Saved.oceandepth", folder / "Saved.oceanfft");
    const Result<GUID, AssetError> savedDepth = assets.GetRegistry().RegisterAssetByPath(folder / "Saved.oceandepth");
    const Result<GUID, AssetError> savedCollision =
        assets.GetRegistry().RegisterAssetByPath(folder / "Saved.oceanfft");
    ASSERT_TRUE(savedDepth.IsOk());
    ASSERT_TRUE(savedCollision.IsOk());
    const std::pair<GUID, GUID> routes[] = {{scannedDepth, scannedCollision},
                                            {savedDepth.Value(), savedCollision.Value()}};
    for (const auto& [depthGuid, collisionGuid] : routes)
    {
        ExpectRecordType(depthGuid, AssetType::OceanDepthCache);
        ExpectRecordType(collisionGuid, AssetType::OceanFFTCollision);
        ECS::World world;
        world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
        Components::OceanRenderer renderer{};
        renderer.FFTCollisionAsset.Set(collisionGuid);
        world.AddComponentImmediate(world.CreateEntity(), renderer);
        Components::OceanDepthCacheSource source{};
        source.CacheAsset.Set(depthGuid);
        world.AddComponentImmediate(world.CreateEntity(), source);
        Engine::Renderer::RenderServices rs;
        OceanExtractionSystem system(&rs);
        system.Update(world, 1.0f / 60.0f);
        const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
        ASSERT_NE(feature, nullptr);
        ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
        system.Update(world, 1.0f / 60.0f);
        EXPECT_EQ(feature->GetInputStats().SavedDepthCaches, 1u);
        auto& provider = static_cast<OceanFeatureCollisionProvider&>(
            rs.GetFeature<OceanRenderFeature>()->GetCollisionProvider());
        EXPECT_NE(provider.GetBakedFFTAsset(), nullptr);
    }
}

namespace
{
// The data that the asset manager publishes for the loaded data asset `guid`. The load is transient, so it does not
// pin the asset: the ocean's release can still unload it.
template <typename TData>
std::weak_ptr<const TData> LoadedAssetData(const GUID& guid)
{
    AssetLoadRequest request;
    request.AssetGuid = guid;
    request.Residency = AssetResidency::Transient;
    const AssetLoadHandle load = EngineCore::GetInstance().GetAssetManager().LoadAsset(request);
    const auto asset = std::dynamic_pointer_cast<const DataAsset<TData>>(load.GetResult());
    return asset ? asset->GetData() : nullptr;
}

// Adds water and a saved depth cache source of `cacheGuid` to `world`, and returns the water's entity.
ECS::EntityHandle AddWaterWithDepthCache(ECS::World& world, const GUID& cacheGuid)
{
    const ECS::EntityHandle water = world.CreateEntity();
    world.AddComponentImmediate(water, Components::OceanSurface{});
    Components::OceanDepthCacheSource source{};
    source.CacheAsset.Set(cacheGuid);
    world.AddComponentImmediate(world.CreateEntity(), source);
    return water;
}
} // namespace

// While the world has no water, the ocean releases a saved depth cache that no update asked for during the hold, and
// holds no reference to its data after that.
TEST_F(OceanSettingsFileNoticeTest, ASavedDepthCacheGoesAfterTheHoldWhileTheWorldHasNoWater)
{
    const std::filesystem::path folder = s_Workspace / "OceanDepthNoWater";
    std::filesystem::create_directories(folder);
    WriteBakedOceanFiles(folder / "Harbor.oceandepth", folder / "Harbor.oceanfft");
    const GUID guid = RegisterOceanAsset(folder, folder / "Harbor.oceandepth", "oceandepthnowater");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    const ECS::EntityHandle water = AddWaterWithDepthCache(world, guid);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    ASSERT_EQ(feature->GetInputStats().SavedDepthCaches, 1u);
    const std::weak_ptr<const OceanDepthCacheAsset> data = LoadedAssetData<OceanDepthCacheAsset>(guid);
    ASSERT_FALSE(data.expired());

    world.DestroyEntityImmediate(water);
    system.Update(world, 1.0f / 60.0f);
    // The unasked time starts at the first update after the last ask.
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    EXPECT_TRUE(data.expired());
}

// Water that comes back within the hold finds its saved depth cache still held: the ocean asks for no asset and uses
// the same data.
TEST_F(OceanSettingsFileNoticeTest, WaterThatComesBackWithinTheHoldFindsItsDepthCacheHeld)
{
    const std::filesystem::path folder = s_Workspace / "OceanDepthWaterBack";
    std::filesystem::create_directories(folder);
    WriteBakedOceanFiles(folder / "Harbor.oceandepth", folder / "Harbor.oceanfft");
    const GUID guid = RegisterOceanAsset(folder, folder / "Harbor.oceandepth", "oceandepthwaterback");
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    const ECS::EntityHandle water = AddWaterWithDepthCache(world, guid);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    const std::weak_ptr<const OceanDepthCacheAsset> data = LoadedAssetData<OceanDepthCacheAsset>(guid);
    ASSERT_FALSE(data.expired());

    world.DestroyEntityImmediate(water);
    system.Update(world, 1.0f / 60.0f);
    system.Update(world, ReleaseHoldSeconds() * 0.5f);
    system.Update(world, ReleaseHoldSeconds() * 0.4f);
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);
    EXPECT_EQ(feature->GetInputStats().SavedDepthCaches, 1u);
    EXPECT_FALSE(data.expired());
}

// While the world has no water, the renderer's preset and its FFT collision data go after the hold in the same way:
// the ocean and its collision provider hold no reference to either.
TEST_F(OceanSettingsFileNoticeTest, TheRenderersPresetAndCollisionDataGoAfterTheHoldWhileTheWorldHasNoWater)
{
    const std::filesystem::path folder = s_Workspace / "OceanRendererNoWater";
    std::filesystem::create_directories(folder);
    WriteBakedOceanFiles(folder / "Sea.oceandepth", folder / "Sea.oceanfft");
    OceanPresetAsset preset;
    preset.Set("Renderer.LodCount", uint64{3u});
    ASSERT_TRUE(preset.SaveJson(folder / "Sea.oceanpreset"));
    const GUID presetGuid = RegisterOceanAsset(folder, folder / "Sea.oceanpreset", "oceanrenderernowater");
    const GUID collisionGuid = EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(
        folder / "Sea.oceanfft", "oceanrenderernowater");
    ASSERT_FALSE(presetGuid.IsNull());
    ASSERT_FALSE(collisionGuid.IsNull());

    ECS::World world;
    const ECS::EntityHandle water = world.CreateEntity();
    world.AddComponentImmediate(water, Components::OceanSurface{});
    const ECS::EntityHandle rendererEntity = world.CreateEntity();
    Components::OceanRenderer renderer{};
    renderer.FFTCollisionAsset.Set(collisionGuid);
    world.AddComponentImmediate(rendererEntity, renderer);
    Components::OceanPresetBinding binding{};
    binding.Preset.Set(presetGuid);
    world.AddComponentImmediate(rendererEntity, binding);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    system.Update(world, 1.0f / 60.0f);
    ASSERT_EQ(feature->GetLodCountLimit(), 3u);
    auto& provider =
        static_cast<OceanFeatureCollisionProvider&>(rs.GetFeature<OceanRenderFeature>()->GetCollisionProvider());
    ASSERT_NE(provider.GetBakedFFTAsset(), nullptr);
    const std::weak_ptr<const OceanPresetAsset> presetData = LoadedAssetData<OceanPresetAsset>(presetGuid);
    const std::weak_ptr<const OceanFFTCollisionAsset> collisionData =
        LoadedAssetData<OceanFFTCollisionAsset>(collisionGuid);
    ASSERT_FALSE(presetData.expired());
    ASSERT_FALSE(collisionData.expired());

    world.DestroyEntityImmediate(water);
    system.Update(world, 1.0f / 60.0f);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    EXPECT_TRUE(presetData.expired());
    EXPECT_TRUE(collisionData.expired());
}

// An update with no water and no cached asset left to release does no ocean work: it takes no file notice, so the
// update in which the water comes back takes all of them with one lock, and it asks for no heap memory. The
// renderer's wave spectrum stays in its cache, which keeps spectra for the life of the ocean.
TEST_F(OceanSettingsFileNoticeTest, AnUpdateWithNoWaterAndNothingToReleaseDoesNoOceanWork)
{
    constexpr int kCountedUpdates = 8;
    const std::filesystem::path folder = s_Workspace / "OceanQuietNoWater";
    std::filesystem::create_directories(folder);
    const std::filesystem::path spectrumPath = folder / "Calm.oceanspectrum";
    std::ofstream(spectrumPath, std::ios::trunc) << WaveSpectrumJson(0);
    const GUID spectrumGuid = RegisterOceanAsset(folder, spectrumPath, "oceanquietnowater");
    ASSERT_FALSE(spectrumGuid.IsNull());

    ECS::World world;
    const ECS::EntityHandle water = world.CreateEntity();
    world.AddComponentImmediate(water, Components::OceanSurface{});
    Components::OceanRenderer renderer{};
    renderer.SpectrumAsset.Set(spectrumGuid);
    world.AddComponentImmediate(world.CreateEntity(), renderer);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));

    world.DestroyEntityImmediate(water);
    system.Update(world, 1.0f / 60.0f);
    // The first update with no water finds nothing that the hold releases.
    system.Update(world, 1.0f / 60.0f);
    // Two notices with updates between them: an update that took notices would take each one with a lock of its own.
    AssetEventDispatcher& dispatcher = EngineCore::GetInstance().GetAssetManager().GetEventDispatcher();
    uint64_t requests = 0;
    for (int update = 0; update < kCountedUpdates; ++update)
    {
        if (update == 0 || update == kCountedUpdates / 2)
            dispatcher.DispatchEvent(
                AssetEvents::AssetModified(spectrumGuid, AssetType::OceanWaveSpectrum, spectrumPath.string()));
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        system.Update(world, 1.0f / 60.0f);
        requests += scope.Count();
    }
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetInputStats().AssetChangeLocks, 1u);

    RecordProperty("HeapRequestsOfTheCountedUpdates", static_cast<int>(requests));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

namespace
{
// The files of an ocean whose renderer binds a preset with a LOD count of 3 and FFT collision data, and whose water
// has a saved depth cache.
struct OceanFiles
{
    GUID Preset;
    GUID Collision;
    GUID Depth;
};

// Writes the files of the ocean into `folder` and registers the folder as the asset source `alias`.
OceanFiles WriteOceanFiles(const std::filesystem::path& folder, const char* alias)
{
    std::filesystem::create_directories(folder);
    WriteBakedOceanFiles(folder / "Sea.oceandepth", folder / "Sea.oceanfft");
    OceanPresetAsset preset;
    preset.Set("Renderer.LodCount", uint64{3u});
    EXPECT_TRUE(preset.SaveJson(folder / "Sea.oceanpreset"));
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    OceanFiles files;
    files.Preset = RegisterOceanAsset(folder, folder / "Sea.oceanpreset", alias);
    files.Collision = assets.ResolveAssetGuid(folder / "Sea.oceanfft", alias);
    files.Depth = assets.ResolveAssetGuid(folder / "Sea.oceandepth", alias);
    EXPECT_FALSE(files.Preset.IsNull());
    EXPECT_FALSE(files.Collision.IsNull());
    EXPECT_FALSE(files.Depth.IsNull());
    return files;
}

// Adds the ocean of `files` to `world`: an entity with the water and a renderer that binds the preset and the collision
// data, and a saved depth cache source on a second entity. Returns the entity of the water and the renderer.
ECS::EntityHandle AddOcean(ECS::World& world, const OceanFiles& files)
{
    const ECS::EntityHandle ocean = AddWaterWithDepthCache(world, files.Depth);
    Components::OceanRenderer renderer{};
    renderer.FFTCollisionAsset.Set(files.Collision);
    world.AddComponentImmediate(ocean, renderer);
    Components::OceanPresetBinding binding{};
    binding.Preset.Set(files.Preset);
    world.AddComponentImmediate(ocean, binding);
    return ocean;
}

// The last update used each file of AddOcean: the preset's LOD count, the saved depth cache and the collision data.
void ExpectTheOceanUsesItsFiles(const OceanRenderFeature& feature)
{
    EXPECT_EQ(feature.GetLodCountLimit(), 3u);
    EXPECT_EQ(feature.GetInputStats().SavedDepthCaches, 1u);
    const auto& provider = static_cast<const OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    EXPECT_NE(provider.GetBakedFFTAsset(), nullptr);
}

// The two ways to switch off the ocean of AddOcean: its renderer, or its entity.
enum class OceanSwitch
{
    Renderer,
    Entity,
};

// Switches the ocean of AddOcean on or off in the way `oceanSwitch` names.
void SetOceanOn(ECS::World& world, ECS::EntityHandle ocean, OceanSwitch oceanSwitch, bool on)
{
    if (oceanSwitch == OceanSwitch::Renderer)
        ASSERT_TRUE(world.SetComponentEnabledImmediate(ocean, ECS::GetComponentTypeId<Components::OceanRenderer>(), on));
    else
        ASSERT_TRUE(world.SetEntityEnabledImmediate(ocean, on));
}

// Switches the ocean off for longer than the hold, then on. The first update after the switch-on uses every file of
// the ocean, and no update since the switch-off asked for an asset. The updates while the ocean is off ask for no
// heap memory.
void ExpectTheOceanComesBackWithItsLoadedData(const std::filesystem::path& folder, const char* alias,
                                              OceanSwitch oceanSwitch)
{
    const OceanFiles files = WriteOceanFiles(folder, alias);
    ECS::World world;
    const ECS::EntityHandle ocean = AddOcean(world, files);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    system.Update(world, 1.0f / 60.0f);
    ExpectTheOceanUsesItsFiles(*feature);

    SetOceanOn(world, ocean, oceanSwitch, false);
    system.Update(world, 1.0f / 60.0f);
    ASSERT_FALSE(feature->HasOcean());
    const uint32 requestsAtTheSwitchOff = feature->GetInputStats().AssetRequests;
    // The unasked time starts at the first update after the last ask. The first update with the ocean off is not
    // counted: it is the first to run these queries.
    system.Update(world, ReleaseHoldSeconds() * 0.6f);
    uint64_t heapRequests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        system.Update(world, ReleaseHoldSeconds() * 0.6f);
        system.Update(world, ReleaseHoldSeconds() * 0.6f);
        heapRequests = scope.Count();
    }
    SetOceanOn(world, ocean, oceanSwitch, true);
    system.Update(world, 1.0f / 60.0f);
    ExpectTheOceanUsesItsFiles(*feature);
    EXPECT_EQ(requestsAtTheSwitchOff + feature->GetInputStats().AssetRequests, 0u);

    testing::Test::RecordProperty("HeapRequestsWhileTheOceanIsOff", static_cast<int>(heapRequests));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(heapRequests, 0u);
}
} // namespace

// An ocean whose renderer is switched off for longer than the hold keeps its loaded data: switched on again, it uses
// its preset, its saved depth cache and its collision data at the first update, with no load.
TEST_F(OceanSettingsFileNoticeTest, ARendererSwitchedOffPastTheHoldComesBackWithItsLoadedData)
{
    ExpectTheOceanComesBackWithItsLoadedData(s_Workspace / "OceanRendererOff", "oceanrendereroff",
                                             OceanSwitch::Renderer);
}

// An ocean on an entity that is inactive for longer than the hold keeps its loaded data, as a switched-off renderer
// does.
TEST_F(OceanSettingsFileNoticeTest, AnOceanEntityInactivePastTheHoldComesBackWithItsLoadedData)
{
    ExpectTheOceanComesBackWithItsLoadedData(s_Workspace / "OceanEntityInactive", "oceanentityinactive",
                                             OceanSwitch::Entity);
}

// While the ocean is drawn, a depth cache source that is switched off or on an inactive entity keeps its loaded cache
// past the hold, and asks for no load when it is on again. The cache of a removed source goes after the hold.
TEST_F(OceanSettingsFileNoticeTest, ASwitchedOffDepthCacheSourceKeepsItsLoadedCache)
{
    const std::filesystem::path folder = s_Workspace / "OceanDepthSourceOff";
    std::filesystem::create_directories(folder);
    constexpr uint32 kSourceCount = 3u;
    const std::string names[kSourceCount] = {"Off", "Inactive", "Removed"};
    for (const std::string& name : names)
        WriteBakedOceanFiles(folder / (name + ".oceandepth"), folder / (name + ".oceanfft"));
    RegisterOceanAsset(folder, folder / "Off.oceandepth", "oceandepthsourceoff");
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    GUID guids[kSourceCount];
    ECS::EntityHandle sources[kSourceCount];
    for (uint32 sourceIndex = 0; sourceIndex < kSourceCount; ++sourceIndex)
    {
        guids[sourceIndex] =
            assets.ResolveAssetGuid(folder / (names[sourceIndex] + ".oceandepth"), "oceandepthsourceoff");
        ASSERT_FALSE(guids[sourceIndex].IsNull()) << names[sourceIndex];
        Components::OceanDepthCacheSource source{};
        source.CacheAsset.Set(guids[sourceIndex]);
        sources[sourceIndex] = world.CreateEntity();
        world.AddComponentImmediate(sources[sourceIndex], source);
    }
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    system.Update(world, 1.0f / 60.0f);
    ASSERT_EQ(feature->GetInputStats().SavedDepthCaches, kSourceCount);
    std::weak_ptr<const OceanDepthCacheAsset> data[kSourceCount];
    for (uint32 i = 0; i < kSourceCount; ++i)
        data[i] = LoadedAssetData<OceanDepthCacheAsset>(guids[i]);

    const ECS::ComponentTypeId sourceType = ECS::GetComponentTypeId<Components::OceanDepthCacheSource>();
    ASSERT_TRUE(world.SetComponentEnabledImmediate(sources[0], sourceType, false));
    ASSERT_TRUE(world.SetEntityEnabledImmediate(sources[1], false));
    world.DestroyEntityImmediate(sources[2]);
    system.Update(world, 1.0f / 60.0f);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    EXPECT_FALSE(data[0].expired());
    EXPECT_FALSE(data[1].expired());
    EXPECT_TRUE(data[2].expired());

    ASSERT_TRUE(world.SetComponentEnabledImmediate(sources[0], sourceType, true));
    ASSERT_TRUE(world.SetEntityEnabledImmediate(sources[1], true));
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);
    EXPECT_EQ(feature->GetInputStats().SavedDepthCaches, 2u);
}

// A preset saved while the ocean is switched off reaches the ocean at the first update after the switch-on, with no
// asset request: the updates while it is off take the file notice, and the cache keeps the reloaded preset.
TEST_F(OceanSettingsFileNoticeTest, APresetSavedWhileTheOceanIsSwitchedOffReachesItAtTheSwitchOn)
{
    const std::filesystem::path folder = s_Workspace / "OceanSavedWhileOff";
    const OceanFiles files = WriteOceanFiles(folder, "oceansavedwhileoff");
    ECS::World world;
    const ECS::EntityHandle ocean = AddOcean(world, files);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    system.Update(world, 1.0f / 60.0f);
    ASSERT_EQ(feature->GetLodCountLimit(), 3u);

    const ECS::ComponentTypeId rendererType = ECS::GetComponentTypeId<Components::OceanRenderer>();
    ASSERT_TRUE(world.SetComponentEnabledImmediate(ocean, rendererType, false));
    system.Update(world, 1.0f / 60.0f);
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.SetHotReloadEnabled(true);
    OceanPresetAsset preset;
    preset.Set("Renderer.LodCount", uint64{2u});
    ASSERT_TRUE(preset.SaveJson(folder / "Sea.oceanpreset"));
    std::string text;
    ASSERT_TRUE(ReadFileTextShared(folder / "Sea.oceanpreset", text));
    SaveAsTheEditorDoes(folder / "Sea.oceanpreset", text);
    assets.Update();
    assets.SetHotReloadEnabled(false);
    system.Update(world, ReleaseHoldSeconds() * 0.6f);
    system.Update(world, ReleaseHoldSeconds() * 0.6f);
    system.Update(world, ReleaseHoldSeconds() * 0.6f);

    ASSERT_TRUE(world.SetComponentEnabledImmediate(ocean, rendererType, true));
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetLodCountLimit(), 2u);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);
}

// While the ocean is switched off, its renderer gets a different preset: the first preset goes after the hold, and the
// collision data stays. The first update after the switch-on asks only for the second preset.
TEST_F(OceanSettingsFileNoticeTest, APresetUnboundWhileTheOceanIsSwitchedOffGoesAfterTheHold)
{
    const std::filesystem::path folder = s_Workspace / "OceanRenamedWhileOff";
    std::filesystem::create_directories(folder);
    OceanPresetAsset calm;
    calm.Set("Renderer.LodCount", uint64{2u});
    ASSERT_TRUE(calm.SaveJson(folder / "Calm.oceanpreset"));
    const OceanFiles files = WriteOceanFiles(folder, "oceanrenamedwhileoff");
    const GUID calmGuid =
        EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(folder / "Calm.oceanpreset", "oceanrenamedwhileoff");
    ASSERT_FALSE(calmGuid.IsNull());
    ECS::World world;
    const ECS::EntityHandle ocean = AddOcean(world, files);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    const std::weak_ptr<const OceanPresetAsset> presetData = LoadedAssetData<OceanPresetAsset>(files.Preset);
    const std::weak_ptr<const OceanFFTCollisionAsset> collisionData =
        LoadedAssetData<OceanFFTCollisionAsset>(files.Collision);
    ASSERT_FALSE(presetData.expired());
    ASSERT_FALSE(collisionData.expired());

    const ECS::ComponentTypeId rendererType = ECS::GetComponentTypeId<Components::OceanRenderer>();
    ASSERT_TRUE(world.SetComponentEnabledImmediate(ocean, rendererType, false));
    system.Update(world, 1.0f / 60.0f);
    world.GetComponentForWrite<Components::OceanPresetBinding>(ocean)->Preset.Set(calmGuid);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    EXPECT_TRUE(presetData.expired());
    EXPECT_FALSE(collisionData.expired());

    ASSERT_TRUE(world.SetComponentEnabledImmediate(ocean, rendererType, true));
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 1u);
    const auto& provider = static_cast<const OceanFeatureCollisionProvider&>(feature->GetCollisionProvider());
    EXPECT_NE(provider.GetBakedFFTAsset(), nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    EXPECT_EQ(feature->GetLodCountLimit(), 2u);
}

// The renderer's preset names the collision data and a settings asset. Switched off for longer than the hold, then on,
// the ocean uses both at the first update, with no load. The updates while the ocean is off ask for no heap memory.
TEST_F(OceanSettingsFileNoticeTest, AnAssetThatTheRenderersPresetNamesComesBackWithNoLoad)
{
    const std::filesystem::path folder = s_Workspace / "OceanPresetNamedAsset";
    std::filesystem::create_directories(folder);
    WriteBakedOceanFiles(folder / "Sea.oceandepth", folder / "Sea.oceanfft");
    OceanSettingsAsset settings;
    settings.Kind = OceanSettingsKind::AnimatedWavesCollision;
    settings.AnimatedWavesCollision.MaximumQueryPoints = 100u;
    ASSERT_TRUE(settings.SaveJson(folder / "Collision.oceansettings"));
    OceanPresetAsset preset;
    preset.Set("Renderer.LodCount", uint64{3u});
    ASSERT_TRUE(preset.SaveJson(folder / "Sea.oceanpreset"));
    const GUID presetGuid = RegisterOceanAsset(folder, folder / "Sea.oceanpreset", "oceanpresetnamedasset");
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID collisionGuid = assets.ResolveAssetGuid(folder / "Sea.oceanfft", "oceanpresetnamedasset");
    const GUID settingsGuid = assets.ResolveAssetGuid(folder / "Collision.oceansettings", "oceanpresetnamedasset");
    ASSERT_FALSE(presetGuid.IsNull());
    ASSERT_FALSE(collisionGuid.IsNull());
    ASSERT_FALSE(settingsGuid.IsNull());
    preset.Set("Renderer.FFTCollisionAsset", collisionGuid.ToString());
    preset.Set("Renderer.AnimatedWavesCollisionSettings", settingsGuid.ToString());
    ASSERT_TRUE(preset.SaveJson(folder / "Sea.oceanpreset"));

    ECS::World world;
    const ECS::EntityHandle ocean = world.CreateEntity();
    world.AddComponentImmediate(ocean, Components::OceanSurface{});
    world.AddComponentImmediate(ocean, Components::OceanRenderer{});
    Components::OceanPresetBinding binding{};
    binding.Preset.Set(presetGuid);
    world.AddComponentImmediate(ocean, binding);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    system.Update(world, 1.0f / 60.0f);
    const auto& provider = static_cast<const OceanFeatureCollisionProvider&>(feature->GetCollisionProvider());
    ASSERT_EQ(feature->GetLodCountLimit(), 3u);
    ASSERT_NE(provider.GetBakedFFTAsset(), nullptr);
    ASSERT_EQ(provider.GetMaxQueryPoints(), 100u);

    const ECS::ComponentTypeId rendererType = ECS::GetComponentTypeId<Components::OceanRenderer>();
    ASSERT_TRUE(world.SetComponentEnabledImmediate(ocean, rendererType, false));
    system.Update(world, 1.0f / 60.0f);
    system.Update(world, ReleaseHoldSeconds() * 0.6f);
    uint64_t heapRequests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        system.Update(world, ReleaseHoldSeconds() * 0.6f);
        system.Update(world, ReleaseHoldSeconds() * 0.6f);
        heapRequests = scope.Count();
    }
    ASSERT_TRUE(world.SetComponentEnabledImmediate(ocean, rendererType, true));
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);
    EXPECT_NE(provider.GetBakedFFTAsset(), nullptr);
    EXPECT_EQ(provider.GetMaxQueryPoints(), 100u);

    RecordProperty("HeapRequestsWhileTheOceanIsOff", static_cast<int>(heapRequests));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(heapRequests, 0u);
}

// The renderer overrides the collision data that its preset names with its own. Switched off for longer than the hold,
// then on, the ocean uses its own collision data at the first update, with no load.
TEST_F(OceanSettingsFileNoticeTest, AnAssetThatTheRendererOverridesInItsPresetComesBackWithNoLoad)
{
    const std::filesystem::path folder = s_Workspace / "OceanPresetOverriddenAsset";
    std::filesystem::create_directories(folder);
    WriteBakedOceanFiles(folder / "Preset.oceandepth", folder / "Preset.oceanfft");
    WriteBakedOceanFiles(folder / "Scene.oceandepth", folder / "Scene.oceanfft");
    OceanPresetAsset preset;
    preset.Set("Renderer.LodCount", uint64{3u});
    ASSERT_TRUE(preset.SaveJson(folder / "Sea.oceanpreset"));
    const GUID presetGuid = RegisterOceanAsset(folder, folder / "Sea.oceanpreset", "oceanpresetoverriddenasset");
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const GUID presetCollisionGuid = assets.ResolveAssetGuid(folder / "Preset.oceanfft", "oceanpresetoverriddenasset");
    const GUID sceneCollisionGuid = assets.ResolveAssetGuid(folder / "Scene.oceanfft", "oceanpresetoverriddenasset");
    ASSERT_FALSE(presetGuid.IsNull());
    ASSERT_FALSE(presetCollisionGuid.IsNull());
    ASSERT_FALSE(sceneCollisionGuid.IsNull());
    preset.Set("Renderer.FFTCollisionAsset", presetCollisionGuid.ToString());
    ASSERT_TRUE(preset.SaveJson(folder / "Sea.oceanpreset"));

    ECS::World world;
    const ECS::EntityHandle ocean = world.CreateEntity();
    world.AddComponentImmediate(ocean, Components::OceanSurface{});
    Components::OceanRenderer renderer{};
    renderer.FFTCollisionAsset.Set(sceneCollisionGuid);
    world.AddComponentImmediate(ocean, renderer);
    Components::OceanPresetBinding binding{};
    binding.Preset.Set(presetGuid);
    binding.Overrides[0].FieldIdentifier = HashStringId("Renderer.FFTCollisionAsset");
    world.AddComponentImmediate(ocean, binding);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    system.Update(world, 1.0f / 60.0f);
    const auto& provider = static_cast<const OceanFeatureCollisionProvider&>(feature->GetCollisionProvider());
    ASSERT_EQ(feature->GetLodCountLimit(), 3u);
    ASSERT_NE(provider.GetBakedFFTAsset(), nullptr);
    const std::weak_ptr<const OceanFFTCollisionAsset> sceneData =
        LoadedAssetData<OceanFFTCollisionAsset>(sceneCollisionGuid);
    ASSERT_FALSE(sceneData.expired());

    const ECS::ComponentTypeId rendererType = ECS::GetComponentTypeId<Components::OceanRenderer>();
    ASSERT_TRUE(world.SetComponentEnabledImmediate(ocean, rendererType, false));
    system.Update(world, 1.0f / 60.0f);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    EXPECT_FALSE(sceneData.expired());
    ASSERT_TRUE(world.SetComponentEnabledImmediate(ocean, rendererType, true));
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);
    EXPECT_NE(provider.GetBakedFFTAsset(), nullptr);
}

// While the ocean is drawn, a box water body and a polygon water body that are switched off keep their loaded material
// presets past the hold, and ask for no load when they are on again.
TEST_F(OceanSettingsFileNoticeTest, SwitchedOffWaterBodiesKeepTheirLoadedMaterialPresets)
{
    const std::filesystem::path folder = s_Workspace / "OceanWaterBodyOff";
    std::filesystem::create_directories(folder);
    OceanPresetAsset preset;
    preset.Set("Surface.ShallowClarityDistance", 4.0);
    ASSERT_TRUE(preset.SaveJson(folder / "Lake.oceanpreset"));
    ASSERT_TRUE(preset.SaveJson(folder / "Pond.oceanpreset"));
    const GUID lakeGuid = RegisterOceanAsset(folder, folder / "Lake.oceanpreset", "oceanwaterbodyoff");
    const GUID pondGuid =
        EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(folder / "Pond.oceanpreset", "oceanwaterbodyoff");
    ASSERT_FALSE(lakeGuid.IsNull());
    ASSERT_FALSE(pondGuid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle box = world.CreateEntity();
    Components::OceanWaterBody boxBody{};
    boxBody.MaterialOverride.Set(lakeGuid);
    world.AddComponentImmediate(box, boxBody);
    world.AddComponentImmediate(box, Components::WorldTransform{});
    const ECS::EntityHandle polygon = world.CreateEntity();
    Components::OceanPolygonWaterBody polygonBody{};
    polygonBody.MaterialOverride.Set(pondGuid);
    world.AddComponentImmediate(polygon, polygonBody);
    world.AddComponentImmediate(polygon, Components::WorldTransform{});
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    const std::weak_ptr<const OceanPresetAsset> lakeData = LoadedAssetData<OceanPresetAsset>(lakeGuid);
    const std::weak_ptr<const OceanPresetAsset> pondData = LoadedAssetData<OceanPresetAsset>(pondGuid);
    ASSERT_FALSE(lakeData.expired());
    ASSERT_FALSE(pondData.expired());

    const ECS::ComponentTypeId boxType = ECS::GetComponentTypeId<Components::OceanWaterBody>();
    const ECS::ComponentTypeId polygonType = ECS::GetComponentTypeId<Components::OceanPolygonWaterBody>();
    ASSERT_TRUE(world.SetComponentEnabledImmediate(box, boxType, false));
    ASSERT_TRUE(world.SetComponentEnabledImmediate(polygon, polygonType, false));
    system.Update(world, 1.0f / 60.0f);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    system.Update(world, ReleaseHoldSeconds() * 1.2f);
    EXPECT_FALSE(lakeData.expired());
    EXPECT_FALSE(pondData.expired());

    ASSERT_TRUE(world.SetComponentEnabledImmediate(box, boxType, true));
    ASSERT_TRUE(world.SetComponentEnabledImmediate(polygon, polygonType, true));
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);
}

// While the ocean is drawn, a switched-off water body that names a preset the ocean has not loaded asks for no load.
TEST_F(OceanSettingsFileNoticeTest, ASwitchedOffWaterBodyThatNamesAnUnloadedPresetAsksForNoLoad)
{
    const std::filesystem::path folder = s_Workspace / "OceanWaterBodyOffUnloaded";
    std::filesystem::create_directories(folder);
    OceanPresetAsset preset;
    preset.Set("Surface.ShallowClarityDistance", 4.0);
    ASSERT_TRUE(preset.SaveJson(folder / "Lake.oceanpreset"));
    const GUID lakeGuid = RegisterOceanAsset(folder, folder / "Lake.oceanpreset", "oceanwaterbodyoffunloaded");
    ASSERT_FALSE(lakeGuid.IsNull());

    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));

    const ECS::EntityHandle box = world.CreateEntity();
    Components::OceanWaterBody body{};
    body.MaterialOverride.Set(lakeGuid);
    world.AddComponentImmediate(box, body);
    world.AddComponentImmediate(box, Components::WorldTransform{});
    ASSERT_TRUE(world.SetComponentEnabledImmediate(box, ECS::GetComponentTypeId<Components::OceanWaterBody>(), false));
    system.Update(world, 1.0f / 60.0f);
    EXPECT_EQ(feature->GetInputStats().AssetRequests, 0u);
}

// The update applies the renderer's preset on each frame. A warm update of an ocean whose renderer binds a preset asks
// for no heap memory on its thread.
TEST_F(OceanSettingsFileNoticeTest, AWarmUpdateWithABoundRendererPresetAsksNoHeap)
{
    constexpr int kWarmUpdates = 4;
    constexpr int kCountedUpdates = 8;
    const OceanFiles files = WriteOceanFiles(s_Workspace / "OceanWarmPreset", "oceanwarmpreset");
    ECS::World world;
    const ECS::EntityHandle ocean = world.CreateEntity();
    world.AddComponentImmediate(ocean, Components::OceanSurface{});
    world.AddComponentImmediate(ocean, Components::OceanRenderer{});
    Components::OceanPresetBinding binding{};
    binding.Preset.Set(files.Preset);
    world.AddComponentImmediate(ocean, binding);
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    system.Update(world, 1.0f / 60.0f);
    const OceanRenderFeature* feature = rs.GetFeature<OceanRenderFeature>();
    ASSERT_NE(feature, nullptr);
    ASSERT_TRUE(UpdateUntilLoadsAreTaken(system, world, *feature));
    for (int update = 0; update < kWarmUpdates; ++update)
        system.Update(world, 1.0f / 60.0f);
    uint64_t heapRequests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int update = 0; update < kCountedUpdates; ++update)
            system.Update(world, 1.0f / 60.0f);
        heapRequests = scope.Count();
    }
    EXPECT_EQ(feature->GetLodCountLimit(), 3u);

    RecordProperty("HeapRequestsOfTheCountedUpdates", static_cast<int>(heapRequests));
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(heapRequests, 0u);
}

// Every ocean file type that the registry finds by a scan gets a record of its own type.
TEST_F(OceanSettingsFileNoticeTest, OceanFilesFoundByAScanAreTypedByTheirExtension)
{
    const std::filesystem::path folder = s_Workspace / "TypedByExtension";
    std::filesystem::create_directories(folder);
    const std::pair<const char*, AssetType> files[] = {{"A.oceandepth", AssetType::OceanDepthCache},
                                                       {"A.oceanfft", AssetType::OceanFFTCollision},
                                                       {"A.oceanspectrum", AssetType::OceanWaveSpectrum},
                                                       {"A.oceansettings", AssetType::OceanSettings},
                                                       {"A.oceanpreset", AssetType::OceanPreset}};
    for (const auto& [name, type] : files)
        std::ofstream(folder / name) << "{}";
    RegisterOceanAsset(folder, folder / files[0].first, "typedbyextension");
    for (const auto& [name, type] : files)
    {
        const GUID guid = EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(folder / name, "typedbyextension");
        ASSERT_FALSE(guid.IsNull()) << name;
        ExpectRecordType(guid, type);
    }
}

// A depth cache source with no asset (one never baked, or one saved with a raw file path) logs one error that
// says to bake it again or choose a file, and not one each update.
TEST_F(OceanSettingsFileNoticeTest, ADepthCacheSourceWithNoAssetLogsOneErrorWithTheFix)
{
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::OceanSurface{});
    const ECS::EntityHandle source = world.CreateEntity();
    world.AddComponentImmediate(source, Components::OceanDepthCacheSource{});
    world.AddComponentImmediate(source, Components::MakeName("Harbor Depth"));
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        for (int update = 0; update < 4; ++update)
            system.Update(world, 1.0f / 60.0f);
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "on entity 'Harbor Depth' names no depth cache asset; bake it "
                                                   "again in its inspector, or choose a .oceandepth file in its "
                                                   "Cache Asset field"),
              1u);
}

TEST(OceanQueryTests, CopyWaterPlaneSnapshotExtractsOceanStateAndClearsWhenAbsent)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    OceanParamsGPU params{};
    params.SeaLevel = 14.5f;
    params.DeepColor = ColorLinear(0.04f, 0.09f, 0.24f, 1.0f);
    params.SubSurfaceShallowCol = ColorLinear(0.35f, 0.72f, 0.65f, 1.0f);
    feature.SetParams(params);
    feature.SetAnchor(OceanAnchor{3, -2});

    OceanRenderFeature::WaterBodyBox box{};
    box.CenterXZ = Mathematics::Vector2(10.0f, -15.0f);
    box.HalfExtentXZ = Mathematics::Vector2(25.0f, 12.0f);
    box.Drawn = true;
    feature.SetWaterBodies({box}, true);

    OceanRenderFeature::WaterBodyPolygon poly{};
    poly.PointCount = 4u;
    poly.PointsXZ[0] = Mathematics::Vector2(0.0f, 0.0f);
    poly.PointsXZ[1] = Mathematics::Vector2(8.0f, 0.0f);
    poly.PointsXZ[2] = Mathematics::Vector2(8.0f, 6.0f);
    poly.PointsXZ[3] = Mathematics::Vector2(0.0f, 6.0f);
    poly.Drawn = true;
    feature.SetWaterBodyPolygons({poly});

    OceanWaterMaterialGPU mat{};
    mat.Bounds = Mathematics::Vector4(-5.0f, -5.0f, 5.0f, 5.0f);
    mat.Deep = ColorLinear(0.08f, 0.22f, 0.18f, 1.0f);
    mat.Shallow = ColorLinear(0.30f, 0.60f, 0.50f, 1.0f);
    mat.Priority = 7;
    feature.SetWaterMaterials({mat});

    OceanRenderFeature::WaterPlaneSnapshot snap{};
    feature.CopyWaterPlaneSnapshot(snap);
    EXPECT_TRUE(snap.HasOcean);
    EXPECT_TRUE(snap.ConstrainSurface);
    EXPECT_FLOAT_EQ(snap.SeaLevel, 14.5f);
    EXPECT_FLOAT_EQ(snap.DeepColor.b, 0.24f);
    EXPECT_FLOAT_EQ(snap.ShallowColor.g, 0.72f);
    EXPECT_EQ(snap.Anchor.SectorX, 3);
    EXPECT_EQ(snap.Anchor.SectorZ, -2);
    ASSERT_EQ(snap.WaterBodies.size(), 1u);
    EXPECT_FLOAT_EQ(snap.WaterBodies[0].CenterXZ.x, 10.0f);
    ASSERT_EQ(snap.WaterBodyPolygons.size(), 1u);
    EXPECT_EQ(snap.WaterBodyPolygons[0].PointCount, 4u);
    ASSERT_EQ(snap.WaterMaterials.size(), 1u);
    EXPECT_EQ(snap.WaterMaterials[0].Priority, 7);

    // Turning ocean off clears all snapshot collections cleanly.
    feature.SetHasOcean(false);
    feature.CopyWaterPlaneSnapshot(snap);
    EXPECT_FALSE(snap.HasOcean);
    EXPECT_TRUE(snap.WaterBodies.empty());
    EXPECT_TRUE(snap.WaterBodyPolygons.empty());
    EXPECT_TRUE(snap.WaterMaterials.empty());
}

TEST(OceanQueryTests, CopyWaterPlaneSnapshotIsThreadSafeUnderConcurrentUpdates)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);

    std::atomic<bool> done{false};
    std::thread writer([&feature, &done]() {
        for (int i = 0; i < 400; ++i)
        {
            OceanParamsGPU p{};
            p.SeaLevel = static_cast<float>(i);
            feature.SetParams(p);

            OceanRenderFeature::WaterBodyBox b{};
            b.CenterXZ = Mathematics::Vector2(static_cast<float>(i), 0.0f);
            b.HalfExtentXZ = Mathematics::Vector2(4.0f, 4.0f);
            feature.SetWaterBodies({b}, (i & 1) != 0);

            OceanWaterMaterialGPU m{};
            m.Priority = i;
            feature.SetWaterMaterials({m});
        }
        done.store(true, std::memory_order_release);
    });

    OceanRenderFeature::WaterPlaneSnapshot snap{};
    uint32 reads = 0u;
    while (!done.load(std::memory_order_acquire) || reads < 64u)
    {
        feature.CopyWaterPlaneSnapshot(snap);
        EXPECT_TRUE(snap.HasOcean);
        EXPECT_GE(snap.SeaLevel, 0.0f);
        ++reads;
    }
    writer.join();
    EXPECT_GE(reads, 64u);
}

TEST(OceanQueryTests, WaterPlaneChangeSerialBumpsOnlyOnWaterPlaneMutations)
{
    OceanRenderFeature feature;
    uint64_t serial = feature.GetWaterPlaneChangeSerial();
    EXPECT_EQ(serial, 1u);

    // Repeating unchanged state keeps the serial fixed (lock-free steady frames).
    feature.SetHasOcean(false);
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), serial);

    feature.SetHasOcean(true);
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), ++serial);
    feature.SetHasOcean(true);
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), serial);

    // Time-only SetParams ticks must not bump the water-plane serial.
    OceanParamsGPU params = feature.GetParams();
    params.Time = 42.0f;
    feature.SetParams(params);
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), serial);

    params.SeaLevel = 8.25f;
    feature.SetParams(params);
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), ++serial);
    feature.SetParams(params);
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), serial);

    params.DeepColor = ColorLinear(0.02f, 0.05f, 0.15f, 1.0f);
    feature.SetParams(params);
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), ++serial);

    params.SubSurfaceShallowCol = ColorLinear(0.20f, 0.65f, 0.55f, 1.0f);
    feature.SetParams(params);
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), ++serial);

    feature.SetAnchor(OceanAnchor{0, 0});
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), serial);
    feature.SetAnchor(OceanAnchor{2, -1});
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), ++serial);
    feature.SetAnchor(OceanAnchor{2, -1});
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), serial);

    OceanRenderFeature::WaterBodyBox box{};
    box.CenterXZ = Mathematics::Vector2(10.0f, 12.0f);
    box.HalfExtentXZ = Mathematics::Vector2(6.0f, 4.0f);
    box.Drawn = true;
    feature.SetWaterBodies({box}, true);
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), ++serial);
    feature.SetWaterBodies({box}, true);
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), serial);

    OceanRenderFeature::WaterBodyPolygon poly{};
    poly.PointCount = 3u;
    poly.PointsXZ[0] = Mathematics::Vector2(0.0f, 0.0f);
    poly.PointsXZ[1] = Mathematics::Vector2(4.0f, 0.0f);
    poly.PointsXZ[2] = Mathematics::Vector2(4.0f, 4.0f);
    poly.Drawn = true;
    feature.SetWaterBodyPolygons({poly});
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), ++serial);
    feature.SetWaterBodyPolygons({poly});
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), serial);

    OceanWaterMaterialGPU mat{};
    mat.Bounds = Mathematics::Vector4(-2.0f, -2.0f, 2.0f, 2.0f);
    mat.Deep = ColorLinear(0.05f, 0.25f, 0.20f, 1.0f);
    mat.Shallow = ColorLinear(0.20f, 0.70f, 0.60f, 1.0f);
    mat.Priority = 3;
    feature.SetWaterMaterials({mat});
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), ++serial);
    feature.SetWaterMaterials({mat});
    EXPECT_EQ(feature.GetWaterPlaneChangeSerial(), serial);
}

// The light under water counts the first four boxes of air. A fifth is named in the log once, and again after the count
// has fitted; a water that takes no light has no use for the boxes and says nothing.
TEST(OceanQueryTests, AFifthBoxOfAirIsReportedOnceWhileTheWaterTakesLight)
{
    ECS::World world;
    const ECS::EntityHandle sea = world.CreateEntity();
    world.AddComponentImmediate(sea, Components::OceanSurface{});
    std::vector<ECS::EntityHandle> rooms;
    const auto addRoom = [&]()
    {
        const ECS::EntityHandle room = world.CreateEntity();
        world.AddComponentImmediate(room, Components::OceanUnderwaterExclusionVolume{});
        world.AddComponentImmediate(room, Components::WorldTransform{});
        rooms.push_back(room);
    };
    for (int i = 0; i < 5; ++i)
        addRoom();
    Engine::Renderer::RenderServices rs;
    OceanExtractionSystem system(&rs);
    std::vector<std::string> lines;
    const auto reports = [&](int updates)
    {
        lines.clear();
        {
            TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
            for (int update = 0; update < updates; ++update)
                system.Update(world, 1.0f / 60.0f);
            Logger::Log::Flush();
        }
        return TestLog::CountLinesContaining(lines, "underwater exclusion volumes");
    };
    EXPECT_EQ(reports(2), 0u) << "the water takes no light";
    world.GetComponentForWrite<Components::OceanSurface>(sea)->UnderwaterLightAttenuation = {0.3f, 0.1f, 0.12f, 1.0f};
    EXPECT_EQ(reports(3), 1u) << "the fifth box, once";
    world.DestroyEntityImmediate(rooms.back());
    EXPECT_EQ(reports(2), 0u) << "four boxes fit";
    addRoom();
    EXPECT_EQ(reports(2), 1u) << "a fifth box again";
}

} // namespace
} // namespace GameEngine::Ocean
