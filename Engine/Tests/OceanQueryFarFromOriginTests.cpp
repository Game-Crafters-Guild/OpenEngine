#include "Ocean/OceanCollisionProvider.h"
#include "Ocean/OceanFFTCollisionAsset.h"
#include "Ocean/OceanGPUQuery.h"
#include "Ocean/OceanQuery.h"
#include "Ocean/OceanRenderFeature.h"

#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <vector>

// The ocean surface query far from the world origin. Conventions: left-handed, +Y up; a query point is a
// WorldPosition whose X and Z the query reads; a sampler works on the point relative to the origin of its own
// 1,024 m sector, so a point within 512 m of the origin on X and Z keeps the bits of a 32-bit world point.
namespace GameEngine::Ocean
{
namespace
{

using Mathematics::WorldPosition;

constexpr float32 kWaveTime = 3.7f;
// One FFT pattern period, the largest cascade tile (0.5 m * 2^15).
constexpr float64 kPatternPeriod = 16384.0;
constexpr float32 kSectorSize = 1024.0f;
constexpr uint32 kFFTCascadeCount = 16u;

// The FFT pattern coordinate, in tiles, that the GPU query shader forms for point `index` in a cascade of
// `worldSize` meters, emulated in 32 bits from the uploaded block.
float32 UploadedPatternCoordinate(const OceanGPUQueryParamsGPU& params, uint32 index, uint32 axis, float32 worldSize)
{
    constexpr float32 kPeriod = static_cast<float32>(kPatternPeriod);
    const float32 reference = axis == 0u ? params.PatternOffsetX : params.PatternOffsetZ;
    const float32 shifted = reference + params.Points[index][2u + axis] * kSectorSize;
    const float32 offset = shifted - kPeriod * std::floor(shifted / kPeriod);
    const float32 scaled = offset / worldSize;
    return params.Points[index][axis] / worldSize + (scaled - std::floor(scaled));
}

// The offset from the combined layout's origin of LOD 0 to point `index`, as the GPU query shader forms it.
float32 UploadedCombinedOffset(const OceanGPUQueryParamsGPU& params, uint32 index, uint32 axis)
{
    const float32 reference = params.Points[index][axis] + params.Points[index][2u + axis] * kSectorSize;
    return reference - params.CombinedCascade.CascadeOriginScale[0][axis];
}

// Three Gerstner waves of free wavelengths, with steepness 0.25, 0.6 and 1.
OceanParamsGPU ThreeFreeWaves(float32 seaLevel)
{
    OceanParamsGPU params{};
    params.SeaLevel = seaLevel;
    params.Time = kWaveTime;
    params.ChoppyScale = 1.0f;
    params.GerstnerWaveCount = 3u;
    params.Waves[0] = GerstnerWave{1.0f, 0.3f, 0.35f, 7.3f, 0.25f, 1.0f};
    params.Waves[1] = GerstnerWave{-0.4f, 1.0f, 0.6f, 13.7f, 0.6f, 1.1f};
    params.Waves[2] = GerstnerWave{0.8f, -0.6f, 1.1f, 31.1f, 1.0f, 0.9f};
    return params;
}

// The Gerstner surface in double at an exact world point. The wave number, the direction and the angular
// frequency are the sampler's 32-bit values, so only the point and the phase are exact.
struct ReferenceSurface
{
    float64 Height = 0.0;
    float64 DisplacementX = 0.0;
    float64 DisplacementZ = 0.0;
};

ReferenceSurface ReferenceAt(const OceanParamsGPU& params, float64 x, float64 z, float64 time)
{
    ReferenceSurface surface{};
    surface.Height = params.SeaLevel;
    for (uint32 i = 0; i < params.GerstnerWaveCount; ++i)
    {
        const GerstnerWave& wave = params.Waves[i];
        const float32 length = std::sqrt(wave.DirectionX * wave.DirectionX + wave.DirectionZ * wave.DirectionZ);
        const float32 directionX = wave.DirectionX / length;
        const float32 directionZ = wave.DirectionZ / length;
        const float32 waveNumber = 6.2831853f / std::max(wave.Wavelength, 1e-3f);
        const float32 phaseSpeed = std::sqrt(9.81f / waveNumber) * wave.Speed;
        const float32 angularFrequency = waveNumber * phaseSpeed;
        const float64 along = static_cast<float64>(directionX) * x + static_cast<float64>(directionZ) * z;
        const float64 phase = static_cast<float64>(waveNumber) * along + time * static_cast<float64>(angularFrequency);
        const float64 choppiness = static_cast<float64>(wave.Steepness) * params.ChoppyScale;
        surface.Height += wave.Amplitude * std::sin(phase);
        surface.DisplacementX += choppiness * wave.Amplitude * std::cos(phase) * directionX;
        surface.DisplacementZ += choppiness * wave.Amplitude * std::cos(phase) * directionZ;
    }
    return surface;
}

// The sampler's normal (central differences of the height 0.5 m apart) in double.
Mathematics::Vector3F64 ReferenceNormal(const OceanParamsGPU& params, float64 x, float64 z)
{
    constexpr float64 kStep = 0.5;
    const float64 slopeX =
        ReferenceAt(params, x - kStep, z, kWaveTime).Height - ReferenceAt(params, x + kStep, z, kWaveTime).Height;
    const float64 slopeZ =
        ReferenceAt(params, x, z - kStep, kWaveTime).Height - ReferenceAt(params, x, z + kStep, kWaveTime).Height;
    const float64 length = std::sqrt(slopeX * slopeX + 4.0 * kStep * kStep + slopeZ * slopeZ);
    return Mathematics::Vector3F64(slopeX / length, 2.0 * kStep / length, slopeZ / length);
}

// Points at 300 km and 10,000 km on X and Z, both signs, each up to 512 m from its own sector's origin.
const WorldPosition kFarPoints[] = {
    {300000.37, 0.0, -299980.61},
    {-300511.29, 0.0, 300123.43},
    {10000000.29, 0.0, 9999999.71},
    {-9999488.83, 0.0, -10000447.17},
};

// The bound against the double reference for a point up to 512 m from its sector's origin: the 32-bit phase of a
// point that close rounds by under 1.2e-4 rad, times the three amplitudes (2.05 m in all).
constexpr float64 kFarHeightBoundMeters = 2.5e-4;
constexpr float64 kFarNormalBound = 5e-4;

// The analytic query 300 km and 10,000 km out returns the height, the displacement and the normal of the exact point.
TEST(OceanQueryFarFromOriginTests, AnalyticQueryFarOutReturnsTheSurfaceOfTheExactPoint)
{
    const OceanParamsGPU params = ThreeFreeWaves(0.0f);
    for (const WorldPosition& point : kFarPoints)
    {
        SCOPED_TRACE(::testing::Message() << "x=" << point.X << " z=" << point.Z);
        const OceanSurfaceSample sample = SampleOceanSurfaceAnalytic(params, point);
        const ReferenceSurface reference = ReferenceAt(params, point.X, point.Z, kWaveTime);
        const Mathematics::Vector3F64 normal = ReferenceNormal(params, point.X, point.Z);
        ASSERT_TRUE(sample.Valid);
        EXPECT_NEAR(sample.Height, reference.Height, kFarHeightBoundMeters);
        EXPECT_NEAR(sample.DisplacementWS[0], reference.DisplacementX, kFarHeightBoundMeters);
        EXPECT_NEAR(sample.DisplacementWS[2], reference.DisplacementZ, kFarHeightBoundMeters);
        EXPECT_NEAR(sample.PositionWS.X, point.X + reference.DisplacementX, kFarHeightBoundMeters);
        EXPECT_NEAR(sample.PositionWS.Z, point.Z + reference.DisplacementZ, kFarHeightBoundMeters);
        EXPECT_NEAR(sample.NormalWS[0], normal.X, kFarNormalBound);
        EXPECT_NEAR(sample.NormalWS[1], normal.Y, kFarNormalBound);
        EXPECT_NEAR(sample.NormalWS[2], normal.Z, kFarNormalBound);
    }
}

// 18 x 16,384 m + 1.0155 m is 1.0155 m from its sector's origin, so the query keeps the precision of a point
// at 1.0155 m: within 1e-5 m of the exact surface.
TEST(OceanQueryFarFromOriginTests, AnalyticQueryAtEighteenPatternPeriodsReadsWithinTenMicrometers)
{
    const OceanParamsGPU params = ThreeFreeWaves(0.0f);
    const WorldPosition point{18.0 * kPatternPeriod + 1.0155, 0.0, 18.0 * kPatternPeriod + 2.37};
    const OceanSurfaceSample sample = SampleOceanSurfaceAnalytic(params, point);
    const ReferenceSurface reference = ReferenceAt(params, point.X, point.Z, kWaveTime);
    EXPECT_NEAR(sample.Height, reference.Height, 1e-5);
    EXPECT_NEAR(sample.DisplacementWS[0], reference.DisplacementX, 1e-5);
    EXPECT_NEAR(sample.DisplacementWS[2], reference.DisplacementZ, 1e-5);
}

// The provider's velocity is the closed-form time derivative of the waves at the query point. 300 km and
// 10,000 km out it is the velocity of the exact point, not of a point on the 32-bit grid.
TEST(OceanQueryFarFromOriginTests, ProviderVelocityFarOutIsTheVelocityOfTheExactPoint)
{
    constexpr float32 kFrameSeconds = 1.0f / 60.0f;
    const WorldPosition far[] = {{18.0 * kPatternPeriod + 1.0155, 0.0, 18.0 * kPatternPeriod + 2.37},
                                 {610.0 * kPatternPeriod + 1.0155, 0.0, -610.0 * kPatternPeriod + 2.37}};
    for (const WorldPosition& point : far)
    {
        SCOPED_TRACE(::testing::Message() << "x=" << point.X << " z=" << point.Z);
        OceanRenderFeature feature;
        feature.SetHasOcean(true);
        OceanParamsGPU params = ThreeFreeWaves(0.0f);
        feature.SetParams(params);
        auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
        provider.SetMode(OceanCollisionProviderMode::AnalyticGerstner);
        OceanCollisionQueryDesc query{};
        query.Owner = 3u;
        query.Points = &point;
        query.Count = 1u;
        query.Fields = OceanQueryField::All;
        const OceanCollisionQueryHandle handle = provider.Submit(query);
        provider.Update();
        params.Time = kWaveTime + kFrameSeconds;
        feature.SetParams(params);
        provider.Submit(query);
        provider.Update();
        OceanSurfaceSample sample{};
        ASSERT_TRUE(provider.CopyResults(handle, &sample, nullptr, 1u));

        // The provider gives the time derivative of the surface at the exact point at the current ocean time.
        constexpr float64 kHalfStep = 1e-4;
        const float64 now = static_cast<float64>(params.Time);
        const float64 seconds = 2.0 * kHalfStep;
        const ReferenceSurface before = ReferenceAt(params, point.X, point.Z, now - kHalfStep);
        const ReferenceSurface after = ReferenceAt(params, point.X, point.Z, now + kHalfStep);
        constexpr float64 kVelocityBound = 1e-3;
        EXPECT_NEAR(sample.VelocityWS[0], (after.DisplacementX - before.DisplacementX) / seconds, kVelocityBound);
        EXPECT_NEAR(sample.VelocityWS[1], (after.Height - before.Height) / seconds, kVelocityBound);
        EXPECT_NEAR(sample.VelocityWS[2], (after.DisplacementZ - before.DisplacementZ) / seconds, kVelocityBound);
    }
}

// A baked FFT whose loop length divides n x 16,384 m reads the same surface n x 16,384 m out as near the origin,
// bit for bit, at 295 km (n = 18) and 9,994 km (n = 610), on X and Z.
TEST(OceanQueryFarFromOriginTests, BakedFFTFarOutReadsTheSurfaceOfItsTwinNearTheOrigin)
{
    OceanFFTCollisionAssetDesc desc{};
    desc.Resolution = 64u;
    desc.FrameCount = 4u;
    desc.TimeResolution = 0.25f;
    desc.LoopPeriod = 1.0f;
    desc.LoopLength = static_cast<float32>(kPatternPeriod);
    desc.SmallestWavelength = 1.0f;
    desc.SpatialResolution = 0.5f;
    desc.SeaLevel = 0.0f;
    desc.SpectrumHash = 7u;
    // A pattern that changes within a texel of 256 m: its value differs between two points 15.6 mm apart.
    std::vector<OceanFFTDisplacementSample> samples(static_cast<size_t>(desc.Resolution) * desc.Resolution *
                                                    desc.FrameCount);
    for (size_t i = 0; i < samples.size(); ++i)
    {
        const float32 phase = static_cast<float32>(i) * 0.7f;
        samples[i] = OceanFFTDisplacementSample{0.4f * std::sin(phase), 1.3f * std::cos(1.3f * phase),
                                                0.3f * std::sin(2.1f * phase)};
    }
    OceanFFTCollisionAsset asset;
    ASSERT_TRUE(asset.Reset(desc, std::move(samples)));

    const WorldPosition nearTwin{1.0155, 0.0, -2.37};
    OceanSurfaceSample nearSample{};
    ASSERT_TRUE(asset.SampleSurface(nearTwin, 0.3f, nearSample));
    for (const float64 periods : {18.0, 610.0})
    {
        for (const float64 sign : {1.0, -1.0})
        {
            const float64 shift = sign * periods * kPatternPeriod;
            const WorldPosition far{nearTwin.X + shift, 0.0, nearTwin.Z - shift};
            SCOPED_TRACE(::testing::Message() << "x=" << far.X << " z=" << far.Z);
            OceanSurfaceSample farSample{};
            ASSERT_TRUE(asset.SampleSurface(far, 0.3f, farSample));
            EXPECT_EQ(std::bit_cast<uint32>(farSample.Height), std::bit_cast<uint32>(nearSample.Height));
            for (uint32 axis = 0; axis < 3u; ++axis)
            {
                EXPECT_EQ(std::bit_cast<uint32>(farSample.DisplacementWS[axis]),
                          std::bit_cast<uint32>(nearSample.DisplacementWS[axis])) << "displacement axis " << axis;
                EXPECT_EQ(std::bit_cast<uint32>(farSample.NormalWS[axis]),
                          std::bit_cast<uint32>(nearSample.NormalWS[axis])) << "normal axis " << axis;
            }
            EXPECT_EQ(farSample.PositionWS.X - shift, nearSample.PositionWS.X);
            EXPECT_EQ(farSample.PositionWS.Z + shift, nearSample.PositionWS.Z);
        }
    }
}

// The distance in meters between two pattern coordinates on a tile of `worldSize` meters, wrapped to one tile.
float64 WrappedPatternDistance(float64 a, float64 b, float64 worldSize)
{
    const float64 tiles = (a - b) - std::round(a - b);
    return std::abs(tiles) * worldSize;
}

// Every point of the uploaded block gives the shader the FFT pattern coordinate of its exact point in every cascade.
// The bound is the 32-bit rounding of the coordinate: under 1e-4 m on the small tiles, where a coordinate holds up
// to 1,024 tiles, and half a 32-bit step of a coordinate below 2 on the large tiles (1.0 mm on the 16,384 m tile).
void ExpectPatternCoordinatesOfTheExactPoints(const OceanGPUQueryParamsGPU& params, const WorldPosition* points,
                                              uint32 count)
{
    constexpr float64 kPatternBoundMeters = 1e-4;
    const float64 halfStepBelowTwo = std::ldexp(0.5, -23);
    for (uint32 i = 0; i < count; ++i)
    {
        for (uint32 cascade = 0; cascade < kFFTCascadeCount; ++cascade)
        {
            const float32 worldSize = 0.5f * static_cast<float32>(1u << cascade);
            const float64 bound = std::max(kPatternBoundMeters, halfStepBelowTwo * worldSize);
            const float64 exactX = points[i].X / worldSize;
            const float64 exactZ = points[i].Z / worldSize;
            EXPECT_LT(WrappedPatternDistance(UploadedPatternCoordinate(params, i, 0u, worldSize), exactX, worldSize),
                      bound) << "point " << i << " cascade " << cascade << " X";
            EXPECT_LT(WrappedPatternDistance(UploadedPatternCoordinate(params, i, 1u, worldSize), exactZ, worldSize),
                      bound) << "point " << i << " cascade " << cascade << " Z";
        }
    }
}

// The GPU query uploads each point so that the shader's FFT pattern coordinate, in every cascade, is the coordinate
// of the exact point; the request holds points in three sectors, so each point keeps its own sector.
TEST(OceanQueryFarFromOriginTests, GPUQueryUploadGivesEachPointThePatternCoordinateOfItsExactPoint)
{
    const WorldPosition far[] = {{300000.37, 0.0, -299980.61}, {301023.83, 0.0, -300990.12},
                                 {9999488.83, 0.0, 10000447.17}};
    OceanGPUQuery query;
    ASSERT_NE(query.Enqueue(far, 3u, 0.0f), 0u);
    OceanParamsGPU ocean{};
    ocean.FFTCascadeCount = kFFTCascadeCount;
    ASSERT_TRUE(query.PrepareNext(ocean, OceanCascadeLayoutGPU{}, OceanAnchor{}, false));
    OceanGPUQueryParamsGPU params{};
    query.FillParams(params);

    ExpectPatternCoordinatesOfTheExactPoints(params, far, 3u);
}

// A combined layout near the points, as the camera-snapped cascade writes it: a 32-bit origin.
OceanCascadeLayoutGPU CombinedLayoutAt(float32 originX, float32 originZ)
{
    OceanCascadeLayoutGPU layout{};
    layout.LodCount = 1u;
    layout.CascadeOriginScale[0] = Mathematics::Vector4(originX, originZ, 0.25f, 0.0f);
    return layout;
}

// The combined cascade's layout reaches the shader in the frame of the request, so a point 300 km out reads it at
// its exact offset from the layout's origin, for a point of the layout's sector and one of the next.
TEST(OceanQueryFarFromOriginTests, GPUQueryReadsTheCombinedLayoutAtTheExactOffsetOfEachPoint)
{
    const WorldPosition far[] = {{300000.37, 0.0, -299980.61}, {301023.83, 0.0, -300990.12}};
    OceanGPUQuery query;
    ASSERT_NE(query.Enqueue(far, 2u, 0.0f), 0u);
    OceanParamsGPU ocean{};
    ocean.FFTCascadeCount = kFFTCascadeCount;
    ASSERT_TRUE(query.PrepareNext(ocean, CombinedLayoutAt(299872.0f, -300800.0f), OceanAnchor{}, true));
    OceanGPUQueryParamsGPU params{};
    query.FillParams(params);

    for (uint32 i = 0; i < 2u; ++i)
    {
        SCOPED_TRACE(::testing::Message() << "point " << i);
        EXPECT_NEAR(UploadedCombinedOffset(params, i, 0u), far[i].X - 299872.0, 1e-4);
        EXPECT_NEAR(UploadedCombinedOffset(params, i, 1u), far[i].Z + 300800.0, 1e-4);
    }
}

// A point's read of the combined layout and of the FFT pattern does not depend on the other points of its request:
// with a first point near the origin and the layout 300 km or 10,000 km out, the far point reads the layout at its
// exact offset, and both points read the pattern at their exact coordinates.
TEST(OceanQueryFarFromOriginTests, GPUQueryReadsTheCombinedLayoutExactlyWhenTheFirstPointIsNearTheOrigin)
{
    const WorldPosition farPoints[] = {{300000.37, 0.0, -299980.61}, {10000000.29, 0.0, -9999488.83}};
    for (const WorldPosition& far : farPoints)
    {
        SCOPED_TRACE(::testing::Message() << "x=" << far.X << " z=" << far.Z);
        const float32 originX = static_cast<float32>(far.X - 128.0);
        const float32 originZ = static_cast<float32>(far.Z - 820.0);
        const WorldPosition request[] = {{0.37, 0.0, 0.0}, far};
        OceanGPUQuery query;
        ASSERT_NE(query.Enqueue(request, 2u, 0.0f), 0u);
        OceanParamsGPU ocean{};
        ocean.FFTCascadeCount = kFFTCascadeCount;
        ASSERT_TRUE(query.PrepareNext(ocean, CombinedLayoutAt(originX, originZ), OceanAnchor{}, true));
        OceanGPUQueryParamsGPU params{};
        query.FillParams(params);

        EXPECT_NEAR(UploadedCombinedOffset(params, 1u, 0u), far.X - static_cast<float64>(originX), 1e-4);
        EXPECT_NEAR(UploadedCombinedOffset(params, 1u, 1u), far.Z - static_cast<float64>(originZ), 1e-4);
        ExpectPatternCoordinatesOfTheExactPoints(params, request, 2u);
    }
}

// The GPU query's pattern offset of the base, before it moved to Mathematics::SectorOriginPatternCoordinate: the
// sector's origin modulo the pattern period in double, rounded once.
float32 BasePatternOffset(int32 sector)
{
    const float64 meters = static_cast<float64>(sector) * Mathematics::kWorldSectorSize;
    return static_cast<float32>(meters - kPatternPeriod * std::floor(meters / kPatternPeriod));
}

// The GPU query's pattern offset keeps the bits of the base over the sector range: every sector within 300 of 0,
// and sectors from -2^20 to 2^20 on a stride of 977, on X and on Z of the opposite sign.
TEST(OceanQueryFarFromOriginTests, GPUQueryPatternOffsetKeepsTheBitsOfTheBaseOverTheSectorRange)
{
    std::vector<int32> sectors;
    for (int32 sector = -300; sector <= 300; ++sector)
        sectors.push_back(sector);
    for (int32 sector = -(1 << 20); sector <= (1 << 20); sector += 977)
        sectors.push_back(sector);
    sectors.push_back(1 << 20);
    OceanParamsGPU ocean{};
    ocean.FFTCascadeCount = kFFTCascadeCount;
    OceanGPUQuery query;
    for (const int32 sector : sectors)
    {
        const float64 origin = static_cast<float64>(sector) * Mathematics::kWorldSectorSize;
        const WorldPosition point{origin + 0.37, 0.0, -origin - 0.61};
        ASSERT_NE(query.Enqueue(&point, 1u, 0.0f), 0u);
        ASSERT_TRUE(query.PrepareNext(ocean, OceanCascadeLayoutGPU{}, OceanAnchor{}, false));
        OceanGPUQueryParamsGPU params{};
        query.FillParams(params);
        ASSERT_EQ(std::bit_cast<uint32>(params.PatternOffsetX), std::bit_cast<uint32>(BasePatternOffset(sector)))
            << sector;
        ASSERT_EQ(std::bit_cast<uint32>(params.PatternOffsetZ), std::bit_cast<uint32>(BasePatternOffset(-sector)))
            << sector;
    }
}

// ---- Near the origin: the bits of a 32-bit world point ----

constexpr uint32 kPinnedPointCount = 4u;
constexpr uint32 kPinnedValueCount = 21u;
// Points within 512 m of the origin on X and Z: one 12 m from the origin, one near the sector edge, two more.
const WorldPosition kPinnedPoints[kPinnedPointCount] = {
    {12.37, 0.0, -19.83}, {511.3, 0.0, -511.7}, {-3.141, 0.0, 77.77}, {0.37, 0.0, 0.0}};

// The bits of main's 32-bit world-point query for each pinned point: the analytic sample's height, displacement,
// normal and surface X and Z; the same nine of the feature's sample under a wave box of weight 0.5 and chop 0.25;
// the provider's closed-form velocity at the time of the second update.
constexpr uint32 kBaseBits[kPinnedPointCount][kPinnedValueCount] = {
    {0x4213ebecu, 0xbf5d738du, 0xbea3a380u, 0x3ef8e07fu, 0x3ebd126cu, 0x3f6db267u, 0x3d1f4f96u,
     0x4138144cu, 0xc19ac055u, 0x42148f90u, 0xbddd738du, 0xbe23a380u, 0x3d78e07fu, 0x3e47ad98u,
     0x3f7b07dbu, 0x3ca83f60u, 0x4144309eu, 0xc19e2767u, 0xbf0c6d86u, 0xc02c6440u, 0x3f838b77u},
    {0x420d99bbu, 0xba2f4380u, 0xbff32f00u, 0x3d8f2785u, 0x3e392e92u, 0x3f7b47beu, 0xbd7d7932u,
     0x43ffa650u, 0xc3ffd0a8u, 0x420f7252u, 0xb9a8ae3fu, 0xbfb81c2cu, 0x3d09c704u, 0x3e0d4dd4u,
     0x3f7d4339u, 0xbd416a09u, 0x43ffa65bu, 0xc3ffd54cu, 0x3f863470u, 0x3ee13e18u, 0xbddaf3b0u},
    {0x4217aedeu, 0x3ed2c9e1u, 0x3f1eeac0u, 0xbeca1032u, 0x3d98bf66u, 0x3f7c446cu, 0x3e1c98d1u,
     0xc02eace9u, 0x429ac02du, 0x42167108u, 0x3d52c9e1u, 0x3e9eeac0u, 0xbd4a1032u, 0x3d1a6ef2u,
     0x3f7f0d23u, 0x3d9e533eu, 0xc045bafdu, 0x429b70fbu, 0xbfbb17aeu, 0xbe00a8bcu, 0x3fb9c77au},
    {0x42113751u, 0x3dfdfa20u, 0xbf7ef880u, 0xbe7702cfu, 0xbdb5cb05u, 0x3f7b8d39u, 0x3e26eb5bu,
     0x3efcef2cu, 0xbe7702cfu, 0x42133542u, 0x3c7dfa20u, 0xbefef880u, 0xbcf702cfu, 0xbd38302bu,
     0x3f7edda7u, 0x3da91e56u, 0x3ec56075u, 0xbcf702cfu, 0x3fca8faeu, 0xbf44fe14u, 0xbfaa48a7u},
};

uint32 Bits(float64 value)
{
    return std::bit_cast<uint32>(static_cast<float32>(value));
}

// The nine pinned values of one sample: height, displacement, normal, surface X and Z. A surface X and Z near the
// origin are 32-bit values, so their bits are those of the value narrowed to 32 bits.
void AppendSampleBits(const OceanSurfaceSample& sample, std::vector<uint32>& out)
{
    out.push_back(Bits(sample.Height));
    for (uint32 axis = 0; axis < 3u; ++axis)
        out.push_back(Bits(sample.DisplacementWS[axis]));
    for (uint32 axis = 0; axis < 3u; ++axis)
        out.push_back(Bits(sample.NormalWS[axis]));
    out.push_back(Bits(sample.PositionWS.X));
    out.push_back(Bits(sample.PositionWS.Z));
}

// A floating body whose query points are within 512 m of the origin on X and Z reads, bit for bit, what a 32-bit
// world point reads: the analytic sample, the feature's sample (with a wave weight and chop) and the velocity.
TEST(OceanQueryFarFromOriginTests, AQueryWithin512MetersOfTheOriginKeepsTheBitsOfTheBase)
{
    const OceanParamsGPU params = ThreeFreeWaves(37.3f);
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(params);
    OceanRenderFeature::WaterBodyWaveBox box{};
    box.HalfX = 600.0f;
    box.HalfZ = 600.0f;
    box.Weight = 0.5f;
    box.Chop = 0.25f;
    feature.SetWaterBodyWaveOverrides({box}, {});

    OceanSurfaceSample featureSamples[kPinnedPointCount]{};
    feature.SampleSurfaces(kPinnedPoints, kPinnedPointCount, featureSamples);

    OceanRenderFeature velocityFeature;
    velocityFeature.SetHasOcean(true);
    OceanParamsGPU velocityParams = params;
    velocityFeature.SetParams(velocityParams);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(velocityFeature.GetCollisionProvider());
    provider.SetMode(OceanCollisionProviderMode::AnalyticGerstner);
    OceanCollisionQueryDesc query{};
    query.Owner = 9u;
    query.Points = kPinnedPoints;
    query.Count = kPinnedPointCount;
    query.Fields = OceanQueryField::All;
    const OceanCollisionQueryHandle handle = provider.Submit(query);
    provider.Update();
    velocityParams.Time = kWaveTime + 1.0f / 60.0f;
    velocityFeature.SetParams(velocityParams);
    provider.Submit(query);
    provider.Update();
    OceanSurfaceSample velocitySamples[kPinnedPointCount]{};
    ASSERT_TRUE(provider.CopyResults(handle, velocitySamples, nullptr, kPinnedPointCount));

    for (uint32 i = 0; i < kPinnedPointCount; ++i)
    {
        std::vector<uint32> bits;
        AppendSampleBits(SampleOceanSurfaceAnalytic(params, kPinnedPoints[i]), bits);
        AppendSampleBits(featureSamples[i], bits);
        for (uint32 axis = 0; axis < 3u; ++axis)
            bits.push_back(Bits(velocitySamples[i].VelocityWS[axis]));
        ASSERT_EQ(bits.size(), kPinnedValueCount);
        ::testing::Message actual;
        for (const uint32 value : bits)
            actual << "0x" << std::hex << value << "u, ";
        for (uint32 valueIndex = 0; valueIndex < kPinnedValueCount; ++valueIndex)
            EXPECT_EQ(bits[valueIndex], kBaseBits[i][valueIndex])
                << "point " << i << " value " << valueIndex << "; actual row: " << actual;
    }
}

} // namespace
} // namespace GameEngine::Ocean
