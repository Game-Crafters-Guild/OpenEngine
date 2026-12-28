// The ocean's readbacks, the raster depth capture, the simulations' pattern inputs and the CPU query read
// the camera-snapped data in the anchor frame. Near the origin the anchor is (0,0) and every value keeps
// the bits of the 32-bit world formula; far out each value is exact in its own frame, and a readback that
// lands after a sector crossing reads the world point it was made for.

#include <gtest/gtest.h>

#include "Mathematics/Vector2.h"
#include "Mathematics/WorldPosition.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanCombineSim.h"
#include "Ocean/OceanDynWavesReadback.h"
#include "Ocean/OceanFoamSim.h"
#include "Ocean/OceanGPUQuery.h"
#include "Ocean/OceanHeightField.h"
#include "Ocean/OceanInputDrawSource.h"
#include "Ocean/OceanRasterDepthCapture.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanWaveMaskSim.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <vector>

namespace GameEngine::Ocean
{

// Writes the CPU copy of a readback as RecordDispatch does when a slot maps, and reads the private snap state.
struct OceanReadbackTestAccess
{
    // Height field and dynamic-wave tiles whose texel (i, j) holds i + 1000 j.
    static void FillHeightField(OceanHeightField& field, const OceanAnchor& anchor, float originX, float originZ)
    {
        field.m_CPUDisplacements.assign(size_t(OceanHeightField::kResolution) * OceanHeightField::kResolution, {});
        for (uint32 j = 0; j < OceanHeightField::kResolution; ++j)
            for (uint32 i = 0; i < OceanHeightField::kResolution; ++i)
                field.m_CPUDisplacements[size_t(j) * OceanHeightField::kResolution + i].Height =
                    static_cast<float>(i + 1000u * j);
        field.m_ReadOriginX = originX;
        field.m_ReadOriginZ = originZ;
        field.m_ReadAnchor = anchor;
        field.m_HasData = true;
    }

    static auto& HeightSamples(OceanHeightField& field) { return field.m_CPUDisplacements; }

    static float MaxVerticalDisplacement(const OceanHeightField& field)
    {
        return field.MeasureMaxVerticalDisplacement();
    }

    static void FillDynWaves(OceanDynWavesReadback& readback, const OceanAnchor& anchor, float originX, float originZ)
    {
        readback.m_CPUHeights.assign(size_t(OceanDynWavesReadback::kResolution) * OceanDynWavesReadback::kResolution,
                                     0.0f);
        for (uint32 j = 0; j < OceanDynWavesReadback::kResolution; ++j)
            for (uint32 i = 0; i < OceanDynWavesReadback::kResolution; ++i)
                readback.m_CPUHeights[size_t(j) * OceanDynWavesReadback::kResolution + i] =
                    static_cast<float>(i + 1000u * j);
        readback.m_ReadOriginX = originX;
        readback.m_ReadOriginZ = originZ;
        readback.m_ReadAnchor = anchor;
        readback.m_HasData = true;
    }

    // A 64 x 64 raster depth readback over `size` meters whose texel (i, j) holds 0.01 (i + 64 j) meters.
    static void FillRasterDepth(OceanRasterDepthCapture& capture, const OceanAnchor& anchor, float originX,
                                float originZ, float size)
    {
        constexpr uint32 kResolution = 64u;
        capture.m_CPUWaterDepth.assign(size_t(kResolution) * kResolution, 0.0f);
        for (uint32 j = 0; j < kResolution; ++j)
            for (uint32 i = 0; i < kResolution; ++i)
                capture.m_CPUWaterDepth[size_t(j) * kResolution + i] = 0.01f * static_cast<float>(i + kResolution * j);
        capture.m_ReadbackResolution = kResolution;
        capture.m_ReadOriginX = originX;
        capture.m_ReadOriginZ = originZ;
        capture.m_ReadSizeX = size;
        capture.m_ReadSizeZ = size;
        capture.m_ReadAnchor = anchor;
        capture.m_HasReadbackData = true;
    }

    static void SetCaptureFootprint(OceanRasterDepthCapture& capture, const OceanAnchor& anchor, float originX,
                                    float originZ)
    {
        capture.m_OriginX = originX;
        capture.m_OriginZ = originZ;
        capture.m_Anchor = anchor;
    }

    static OceanRasterDepthCapture::Footprint SnapFootprint(const OceanSnapEye& eye, float size, uint32 resolution)
    {
        return OceanRasterDepthCapture::SnapFootprint(eye, size, size, resolution);
    }
};

} // namespace GameEngine::Ocean

using namespace GameEngine;
using namespace GameEngine::Ocean;

namespace
{

// The anchor 300 km out: sector (293, -294), origin (300,032, -301,056).
constexpr OceanAnchor kFarAnchor{293, -294};
// The next sector on X: a crossing moves every anchor-frame X by -1,024 m.
constexpr OceanAnchor kNextAnchor{294, -294};
// That origin modulo the 16,384 m FFT pattern period.
constexpr float kFarPatternOffsetX = 5120.0f;
constexpr float kFarPatternOffsetZ = 10240.0f;

// Eyes near the origin: one on integers, P1b's eye, and two off the half-tile grid.
const std::vector<Mathematics::Vector3> kNearEyes{
    {12.0f, 6.0f, -20.0f}, {12.37f, 6.21f, -19.83f}, {-300.61f, 6.0f, 411.07f}, {511.3f, 6.0f, -511.7f}};

uint32_t Bits(float value)
{
    return std::bit_cast<uint32_t>(value);
}

// The 32-bit snap of the base: floor((eye - 256) / 2) * 2, the min corner of the 512 m tile.
float BaseTileCorner(float eye)
{
    return std::floor((eye - 256.0f) / 2.0f) * 2.0f;
}

} // namespace

TEST(OceanAnchorReadback, VerticalMaximumIncludesEverySampleAndIgnoresNaNs)
{
    OceanHeightField field;
    OceanReadbackTestAccess::FillHeightField(field, kFarAnchor, 0.0f, 0.0f);
    auto& samples = OceanReadbackTestAccess::HeightSamples(field);
    samples.front().Dy = -0.0f;
    samples[1].Dy = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(Bits(OceanReadbackTestAccess::MaxVerticalDisplacement(field)), Bits(0.0f));

    samples.front().Dy = 3.0f;
    samples[samples.size() / 2].Dy = -4.0f;
    for (size_t i = samples.size() - 16; i < samples.size(); ++i)
    {
        samples[i].Dy = -5.0f;
        EXPECT_EQ(OceanReadbackTestAccess::MaxVerticalDisplacement(field), 5.0f) << i;
        samples[i].Dy = 0.0f;
    }
    EXPECT_EQ(OceanReadbackTestAccess::MaxVerticalDisplacement(field), 4.0f);
    samples.front().Dy = std::numeric_limits<float>::infinity();
    EXPECT_EQ(OceanReadbackTestAccess::MaxVerticalDisplacement(field), std::numeric_limits<float>::infinity());
}

// Near the origin the height field and the dynamic-wave tiles snap as the 32-bit world formula, bit for bit, and
// the height query's pattern offset is +0.
TEST(OceanAnchorReadback, NearTheOriginTheTilesKeepTheBitsOfTheWorldSnap)
{
    for (const Mathematics::Vector3& eye : kNearEyes)
    {
        SCOPED_TRACE(::testing::Message() << "eye " << eye.x << ", " << eye.z);
        OceanHeightField field;
        field.BeginFrame(OceanSnapEye{OceanAnchor{}, eye.x, eye.z});
        OceanHeightQueryParamsGPU params{};
        field.FillParams(params);
        EXPECT_EQ(Bits(params.OriginX), Bits(BaseTileCorner(eye.x)));
        EXPECT_EQ(Bits(params.OriginZ), Bits(BaseTileCorner(eye.z)));
        EXPECT_EQ(Bits(params.PatternOffsetX), 0u);
        EXPECT_EQ(Bits(params.PatternOffsetZ), 0u);

        OceanDynWavesReadback readback;
        readback.BeginFrame(OceanSnapEye{OceanAnchor{}, eye.x, eye.z});
        OceanDynWavesQueryParamsGPU dynParams{};
        readback.FillParams(dynParams);
        EXPECT_EQ(Bits(dynParams.OriginX), Bits(BaseTileCorner(eye.x)));
        EXPECT_EQ(Bits(dynParams.OriginZ), Bits(BaseTileCorner(eye.z)));
    }
}

// 300 km out the height field's tile is relative to the anchor origin and on the world texel grid, and the height
// query reads the FFT pattern at the anchor's offset.
TEST(OceanAnchorReadback, FarOutTheHeightFieldTileIsInTheAnchorFrameWithTheAnchorsPatternOffset)
{
    OceanHeightField field;
    field.BeginFrame(OceanSnapEye{kFarAnchor, 100.37f, -200.61f});
    OceanHeightQueryParamsGPU params{};
    field.FillParams(params);
    EXPECT_EQ(params.OriginX, BaseTileCorner(100.37f));
    EXPECT_EQ(params.OriginZ, BaseTileCorner(-200.61f));
    EXPECT_EQ(params.PatternOffsetX, kFarPatternOffsetX);
    EXPECT_EQ(params.PatternOffsetZ, kFarPatternOffsetZ);
}

// A bake made in one anchor and read after the anchor crossed to the next sector reads the texel of the same world
// point: the read moves the query point into the anchor of the bake.
TEST(OceanAnchorReadback, AHeightFieldBakeReadAfterASectorCrossingReadsItsWorldPoint)
{
    OceanHeightField field;
    OceanReadbackTestAccess::FillHeightField(field, kFarAnchor, -256.0f, -256.0f);
    float inBake = 0.0f;
    ASSERT_TRUE(field.Sample(kFarAnchor, 11.0f, 3.0f, inBake));
    EXPECT_EQ(inBake, static_cast<float>(133u + 1000u * 129u));
    float afterCrossing = 0.0f;
    ASSERT_TRUE(field.Sample(kNextAnchor, 11.0f - 1024.0f, 3.0f, afterCrossing));
    EXPECT_EQ(afterCrossing, inBake);
}

TEST(OceanAnchorReadback, ADynamicWaveReadbackReadAfterASectorCrossingReadsItsWorldPoint)
{
    OceanDynWavesReadback readback;
    OceanReadbackTestAccess::FillDynWaves(readback, kFarAnchor, -256.0f, -256.0f);
    float inQuery = 0.0f;
    ASSERT_TRUE(readback.Sample(kFarAnchor, 11.0f, 3.0f, inQuery));
    float afterCrossing = 0.0f;
    ASSERT_TRUE(readback.Sample(kNextAnchor, 11.0f - 1024.0f, 3.0f, afterCrossing));
    EXPECT_EQ(afterCrossing, inQuery);
}

// The raster depth capture snaps its center to the world texel grid in the eye's anchor. Its texel is 600 / 512 =
// 1.171875 m, which does not divide the anchor origin, so a snap without the anchor's phase misses the grid.
TEST(OceanAnchorReadback, FarOutTheRasterCaptureIsOnTheWorldTexelGrid)
{
    constexpr float kSize = 600.0f;
    constexpr uint32 kResolution = 512u;
    constexpr double kTexel = 600.0 / 512.0;
    const auto footprint =
        OceanReadbackTestAccess::SnapFootprint(OceanSnapEye{kFarAnchor, 100.37f, -200.61f}, kSize, kResolution);
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(kFarAnchor);
    for (const double world : {origin.X + footprint.CenterX, origin.Z + footprint.CenterZ})
    {
        const double texels = world / kTexel;
        EXPECT_LT(std::abs(texels - std::round(texels)), 1e-6) << world;
    }
    EXPECT_LE(std::abs(footprint.CenterX - 100.37f), 0.5 * kTexel);
    EXPECT_EQ(footprint.OriginX, footprint.CenterX - kSize * 0.5f);
}

// Near the origin the capture's footprint is round(eye / texel) * texel and its min corner, bit for bit.
TEST(OceanAnchorReadback, NearTheOriginTheRasterCaptureKeepsTheBitsOfTheWorldSnap)
{
    constexpr float kSize = 600.0f;
    constexpr float kTexel = kSize / 512.0f;
    for (const Mathematics::Vector3& eye : kNearEyes)
    {
        const auto footprint =
            OceanReadbackTestAccess::SnapFootprint(OceanSnapEye{OceanAnchor{}, eye.x, eye.z}, kSize, 512u);
        EXPECT_EQ(Bits(footprint.CenterX), Bits(std::round(eye.x / kTexel) * kTexel));
        EXPECT_EQ(Bits(footprint.CenterZ), Bits(std::round(eye.z / kTexel) * kTexel));
        EXPECT_EQ(Bits(footprint.OriginX), Bits(std::round(eye.x / kTexel) * kTexel - kSize * 0.5f));
    }
}

// The seabed bake and the query read the capture in their own anchor: its footprint and its readback move by the
// exact sector step.
TEST(OceanAnchorReadback, TheRasterCaptureIsReadInTheAnchorOfItsReader)
{
    OceanRasterDepthCapture capture;
    OceanReadbackTestAccess::SetCaptureFootprint(capture, kFarAnchor, -300.25f, 40.5f);
    const Mathematics::Vector3 same = capture.GetOrigin(kFarAnchor);
    EXPECT_EQ(Bits(same.x), Bits(-300.25f));
    EXPECT_EQ(Bits(same.z), Bits(40.5f));
    const Mathematics::Vector3 next = capture.GetOrigin(kNextAnchor);
    EXPECT_EQ(next.x, -1324.25f);
    EXPECT_EQ(next.z, 40.5f);

    OceanReadbackTestAccess::FillRasterDepth(capture, kFarAnchor, -32.0f, -32.0f, 64.0f);
    float inCapture = 0.0f;
    ASSERT_TRUE(capture.SampleDepth(kFarAnchor, 10.5f, 3.5f, inCapture));
    EXPECT_FLOAT_EQ(inCapture, 0.01f * static_cast<float>(42u + 64u * 35u));
    float afterCrossing = 0.0f;
    ASSERT_TRUE(capture.SampleDepth(kNextAnchor, 10.5f - 1024.0f, 3.5f, afterCrossing));
    EXPECT_EQ(afterCrossing, inCapture);
}

// The combine and foam simulations read the FFT pattern at their cascade's anchor: +0 near the origin, the
// anchor origin modulo the pattern period far out.
TEST(OceanAnchorReadback, TheSimulationsTakeThePatternOffsetOfTheirAnchor)
{
    OceanCombineSim combine;
    OceanFoamSim foam;
    for (const OceanAnchor anchor : {OceanAnchor{}, kFarAnchor})
    {
        const bool far = anchor == kFarAnchor;
        combine.BeginFrame(OceanSnapEye{anchor, 12.37f, -19.83f});
        OceanCombineParamsGPU combineParams{};
        combine.FillParams(combineParams);
        EXPECT_EQ(Bits(combineParams.PatternOffsetX), Bits(far ? kFarPatternOffsetX : 0.0f));
        EXPECT_EQ(Bits(combineParams.PatternOffsetZ), Bits(far ? kFarPatternOffsetZ : 0.0f));

        const uint32 writeIndex = foam.BeginSubstep(OceanSnapEye{anchor, 12.37f, -19.83f});
        OceanFoamParamsGPU foamParams{};
        foam.FillParams(foamParams, writeIndex, 0u);
        EXPECT_EQ(Bits(foamParams.PatternOffsetX), Bits(far ? kFarPatternOffsetX : 0.0f));
        EXPECT_EQ(Bits(foamParams.PatternOffsetZ), Bits(far ? kFarPatternOffsetZ : 0.0f));
    }
}

// The wave mask adds to each local wave the phase of its anchor origin, reduced in double: 0 at anchor (0,0), and
// far out k * dot(direction, origin) modulo 2 pi within the rounding of one float.
TEST(OceanAnchorReadback, TheWaveMaskTakesEachLocalWavesPhaseAtItsAnchor)
{
    OceanWaveMaskSourceGPU source{};
    source.WaveChopFeather[3] = 2.0f;
    source.LocalWaves[0] = Mathematics::Vector4(1.0f, 12.0f, 0.6f, 0.8f);
    source.LocalWaves[1] = Mathematics::Vector4(0.5f, 7.3f, -1.0f, 0.0f);
    OceanWaveMaskSim mask;
    mask.SetSources(&source, 1u);

    mask.BeginFrame(OceanSnapEye{OceanAnchor{}, 12.37f, -19.83f});
    OceanWaveMaskParamsGPU nearParams{};
    mask.FillParams(nearParams);
    EXPECT_EQ(nearParams.SourceWavePhases[0][0], 0.0f);
    EXPECT_EQ(nearParams.SourceWavePhases[0][1], 0.0f);

    mask.BeginFrame(OceanSnapEye{kFarAnchor, 12.37f, -19.83f});
    OceanWaveMaskParamsGPU farParams{};
    mask.FillParams(farParams);
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(kFarAnchor);
    constexpr double kTwoPi = 2.0 * std::numbers::pi;
    const double k0 = static_cast<double>(6.2831853f / 12.0f);
    const double k1 = static_cast<double>(6.2831853f / 7.3f);
    // The shader normalizes the direction in 32 bits; the phase takes the same unit direction.
    const float length = std::sqrt(0.6f * 0.6f + 0.8f * 0.8f);
    const double expected[2] = {
        std::fmod(k0 * (static_cast<double>(0.6f / length) * origin.X +
                        static_cast<double>(0.8f / length) * origin.Z),
                  kTwoPi),
        std::fmod(k1 * -origin.X, kTwoPi)};
    for (uint32 wave = 0; wave < 2u; ++wave)
    {
        const double reference = expected[wave] < 0.0 ? expected[wave] + kTwoPi : expected[wave];
        EXPECT_NEAR(farParams.SourceWavePhases[0][wave], reference, 1e-6) << "wave " << wave;
    }
}

// The GPU query reads the combined layout in the anchor it was written in: a layout relative to an anchor
// 300 km out reaches the shader at the same exact offsets as that layout in world coordinates.
TEST(OceanAnchorReadback, TheGPUQueryReadsTheCombinedLayoutInItsAnchor)
{
    const Mathematics::WorldPosition far[] = {{300000.37, 0.0, -299980.61}, {301023.83, 0.0, -300990.12}};
    OceanGPUQuery query;
    ASSERT_NE(query.Enqueue(far, 2u, 0.0f), 0u);
    OceanParamsGPU ocean{};
    ocean.FFTCascadeCount = kOceanFFTCascades;
    OceanCascadeLayoutGPU layout{};
    layout.LodCount = 1u;
    layout.CascadeOriginScale[0] = Mathematics::Vector4(-160.0f, 256.0f, 0.25f, 0.0f);
    ASSERT_TRUE(query.PrepareNext(ocean, layout, kFarAnchor, true));
    OceanGPUQueryParamsGPU params{};
    query.FillParams(params);

    const Mathematics::WorldPosition origin = OceanAnchorOrigin(kFarAnchor);
    for (uint32 i = 0; i < 2u; ++i)
    {
        SCOPED_TRACE(::testing::Message() << "point " << i);
        const Mathematics::Vector4& point = params.Points[i];
        const Mathematics::Vector4& layer = params.CombinedCascade.CascadeOriginScale[0];
        const double offsetX = static_cast<double>(point[0]) + static_cast<double>(point[2]) * 1024.0 - layer[0];
        const double offsetZ = static_cast<double>(point[1]) + static_cast<double>(point[3]) * 1024.0 - layer[1];
        EXPECT_NEAR(offsetX, far[i].X - (origin.X - 160.0), 1e-4);
        EXPECT_NEAR(offsetZ, far[i].Z - (origin.Z + 256.0), 1e-4);
    }
}

// 300 km out the query reads the water bodies, the typed inputs and the local waves at its exact point: the
// footprints in the anchor frame, the waves at the point relative to its own sector.
TEST(OceanAnchorReadback, FarOutTheQueryReadsTheAnchorFrameRecordsAtItsExactPoint)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetAnchor(kFarAnchor);
    OceanParamsGPU params{};
    params.Time = 3.7f;
    feature.SetParams(params);
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(kFarAnchor);

    OceanRenderFeature::WaterBodyBox body{};
    body.CenterXZ = Mathematics::Vector2(10.0f, 20.0f);
    body.HalfExtentXZ = Mathematics::Vector2(5.0f, 5.0f);
    feature.SetWaterBodies({body}, true);
    const Mathematics::WorldPosition inside{origin.X + 11.25, 0.0, origin.Z + 21.5};
    EXPECT_TRUE(feature.SampleSurface(inside).Valid);
    EXPECT_TRUE(feature.SampleFlow(inside).Valid);
    EXPECT_FALSE(feature.SampleSurface({origin.X + 16.5, 0.0, origin.Z + 21.5}).Valid);

    OceanInputDrawPacket wave{};
    wave.Family = OceanInputFamily::AnimatedWaves;
    wave.Blend = OceanInputBlendMode::Additive;
    wave.CenterX = 10.0f;
    wave.CenterZ = 20.0f;
    wave.ExtentX = 50.0f;
    wave.ExtentZ = 50.0f;
    wave.Value[0] = 0.5f;
    wave.Value[1] = 9.0f;
    wave.Value[2] = 0.6f;
    wave.Value[3] = 0.8f;
    feature.SetTypedInputPackets({wave});
    // The query normalizes the direction in 32 bits; the reference takes the same unit direction.
    const float length = std::sqrt(0.6f * 0.6f + 0.8f * 0.8f);
    const double k = static_cast<double>(6.28318530718f / 9.0f);
    const double typedPhase =
        k * (static_cast<double>(0.6f / length) * inside.X + static_cast<double>(0.8f / length) * inside.Z) +
        std::sqrt(9.81 * k) * 3.7;
    EXPECT_NEAR(feature.SampleSurface(inside).Height, 0.5 * std::sin(typedPhase), 1e-5);

    OceanRenderFeature::WaterBodyWaveBox local{};
    local.CenterX = 10.0f;
    local.CenterZ = 20.0f;
    local.HalfX = 100.0f;
    local.HalfZ = 100.0f;
    local.LocalAmplitude = 1.0f;
    local.LocalWavelength = 12.0f;
    local.LocalDirX = 1.0f;
    local.LocalDirZ = 0.0f;
    feature.SetWaterBodyWaveOverrides({local}, {});
    const double localK = static_cast<double>(6.28318530718f / 12.0f);
    const double localPhase = localK * inside.X + 3.7 * localK * std::sqrt(9.81 / localK);
    EXPECT_NEAR(feature.SampleWaterBodyWaveOverride(inside, 3.7f).LocalHeight, std::sin(localPhase), 1e-5);
}

// Near the origin a local wave and a typed animated wave keep the bits of the 32-bit world phase.
TEST(OceanAnchorReadback, NearTheOriginTheQueryWavesKeepTheBitsOfTheWorldPhase)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    OceanRenderFeature::WaterBodyWaveBox local{};
    local.HalfX = 6000.0f;
    local.HalfZ = 6000.0f;
    local.LocalAmplitude = 1.0f;
    local.LocalWavelength = 12.0f;
    local.LocalDirX = 0.6f;
    local.LocalDirZ = 0.8f;
    feature.SetWaterBodyWaveOverrides({local}, {});
    OceanInputDrawPacket wave{};
    wave.Family = OceanInputFamily::AnimatedWaves;
    wave.Blend = OceanInputBlendMode::Additive;
    wave.ExtentX = 6000.0f;
    wave.ExtentZ = 6000.0f;
    wave.Value[0] = 0.5f;
    wave.Value[1] = 9.0f;
    wave.Value[2] = 0.6f;
    wave.Value[3] = 0.8f;
    feature.SetTypedInputPackets({wave});
    OceanParamsGPU params{};
    params.Time = 3.7f;
    feature.SetParams(params);
    // The base: the phase of the 32-bit world point, with the direction normalized in 32 bits.
    const float length = std::sqrt(0.6f * 0.6f + 0.8f * 0.8f);
    const float dirX = 0.6f / length;
    const float dirZ = 0.8f / length;
    for (const Mathematics::Vector3& eye : kNearEyes)
    {
        SCOPED_TRACE(::testing::Message() << "point " << eye.x << ", " << eye.z);
        const float k = 6.28318530718f / 12.0f;
        const float c = std::sqrt(9.81f / k);
        const float localPhase = k * (dirX * eye.x + dirZ * eye.z) + 3.7f * k * c;
        const Mathematics::WorldPosition point{eye.x, 0.0, eye.z};
        EXPECT_EQ(Bits(feature.SampleWaterBodyWaveOverride(point, 3.7f).LocalHeight), Bits(std::sin(localPhase)));

        const float typedK = 6.28318530718f / 9.0f;
        const float typedPhase = typedK * (dirX * eye.x + dirZ * eye.z) + std::sqrt(9.81f * typedK) * 3.7f;
        // The base's vertical displacement: the local wave added to the flat analytic sample, then the input.
        const float localHeight = std::sin(localPhase);
        const float afterLocal = std::abs(localHeight) >= 1e-5f ? 0.0f + localHeight : 0.0f;
        const float typedHeight = 0.5f * std::sin(typedPhase);
        const float expected = std::clamp(
            OceanInputDrawRegistry::ApplyBlend(afterLocal, typedHeight, 1.0f, OceanInputBlendMode::Additive), -10.0f,
            10.0f);
        EXPECT_EQ(Bits(feature.SampleSurface(point).DisplacementWS[1]), Bits(expected));
    }
}
