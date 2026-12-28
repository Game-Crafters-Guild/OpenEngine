#include "Terrain/Heightfield.h"
#include "Terrain/TerrainNoiseFrame.h"
#include "Terrain/TerrainNoiseStack.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <set>
#include <span>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Terrain;

TEST(HeightfieldTests, DefaultConstruct_IsEmpty)
{
    HeightfieldData hf;
    EXPECT_TRUE(hf.IsEmpty());
    EXPECT_EQ(hf.GetWidth(), 0u);
    EXPECT_EQ(hf.GetHeight(), 0u);
}

TEST(HeightfieldTests, Construct_WithDimensions)
{
    HeightfieldData hf(33, 33, 0.5f);
    EXPECT_FALSE(hf.IsEmpty());
    EXPECT_EQ(hf.GetWidth(), 33u);
    EXPECT_EQ(hf.GetHeight(), 33u);
    EXPECT_EQ(hf.GetSampleCount(), 33u * 33u);
    EXPECT_FLOAT_EQ(hf.GetSample(0, 0), 0.5f);
    EXPECT_FLOAT_EQ(hf.GetSample(16, 16), 0.5f);
}

TEST(HeightfieldTests, SetSample_ReadBack)
{
    HeightfieldData hf(5, 5, 0.0f);
    hf.SetSample(2, 3, 42.0f);
    EXPECT_FLOAT_EQ(hf.GetSample(2, 3), 42.0f);
    EXPECT_FLOAT_EQ(hf.GetSample(0, 0), 0.0f);
}

TEST(HeightfieldTests, SampleBilinear_CenterOfSample)
{
    HeightfieldData hf(3, 3, 0.0f);
    hf.SetSample(1, 1, 1.0f);

    // UV (0.5, 0.5) maps to the center sample (1,1) in a 3x3 grid
    float value = hf.SampleBilinear(0.5f, 0.5f);
    EXPECT_FLOAT_EQ(value, 1.0f);
}

TEST(HeightfieldTests, SampleBilinear_Interpolation)
{
    HeightfieldData hf(2, 2, 0.0f);
    // 2x2 grid: corners at UV (0,0), (1,0), (0,1), (1,1)
    hf.SetSample(0, 0, 0.0f);
    hf.SetSample(1, 0, 1.0f);
    hf.SetSample(0, 1, 0.0f);
    hf.SetSample(1, 1, 1.0f);

    // Mid-X should give 0.5
    float mid = hf.SampleBilinear(0.5f, 0.0f);
    EXPECT_NEAR(mid, 0.5f, 0.01f);
}

TEST(HeightfieldTests, SampleBilinear_ClampEdges)
{
    HeightfieldData hf(3, 3, 1.0f);
    // Values outside [0,1] should clamp
    EXPECT_FLOAT_EQ(hf.SampleBilinear(-0.1f, 0.5f), 1.0f);
    EXPECT_FLOAT_EQ(hf.SampleBilinear(1.1f, 0.5f), 1.0f);
}

TEST(HeightfieldTests, SampleBilinearTexel_TexelOutsideTheFieldReadsTheEdgeSample)
{
    HeightfieldData hf(3, 3, 0.0f);
    hf.SetSample(0, 2, 4.0f);
    // Both X taps of texel -3 clamp to sample 0, both Z taps of texel 5 to sample 2.
    EXPECT_FLOAT_EQ(hf.SampleBilinearTexel(-3, 0.5f, 2, 0.0f), 4.0f);
    EXPECT_FLOAT_EQ(hf.SampleBilinearTexel(0, 0.0f, 5, 0.5f), 4.0f);
}

namespace
{
// The bytes of a raw .r16 file that holds `samples`.
std::vector<uint8> RawU16Bytes(std::span<const uint16> samples)
{
    std::vector<uint8> bytes(samples.size_bytes());
    std::memcpy(bytes.data(), samples.data(), bytes.size());
    return bytes;
}
} // namespace

TEST(HeightfieldTests, LoadFromRawUInt16_NormalizesSamples)
{
    // Row-major (z * width + x): (0,0)=0, (1,0)=65535, (0,1)=32768, (1,1)=16384.
    const uint16 samples[4] = {0, 65535, 32768, 16384};

    HeightfieldData hf;
    ASSERT_TRUE(hf.LoadFromRawUInt16(RawU16Bytes(samples), 2, 2));
    EXPECT_EQ(hf.GetWidth(), 2u);
    EXPECT_EQ(hf.GetHeight(), 2u);
    EXPECT_FLOAT_EQ(hf.GetSample(0, 0), 0.0f);
    EXPECT_FLOAT_EQ(hf.GetSample(1, 0), 1.0f);
    EXPECT_FLOAT_EQ(hf.GetSample(0, 1), 32768.0f / 65535.0f);
    EXPECT_FLOAT_EQ(hf.GetSample(1, 1), 16384.0f / 65535.0f);
}

TEST(HeightfieldTests, LoadFromRawUInt16_ShortFileFails)
{
    const uint16 samples[2] = {1, 2};

    HeightfieldData hf;
    EXPECT_FALSE(hf.LoadFromRawUInt16(RawU16Bytes(samples), 2, 2)); // needs 4 samples, file has 2
    EXPECT_TRUE(hf.IsEmpty());
}

TEST(HeightfieldTests, ComputeNormal_FlatTerrain)
{
    HeightfieldData hf(5, 5, 0.0f);
    auto normal = hf.ComputeNormal(2, 2, 1.0f, 1.0f);
    // Flat terrain should have normal pointing straight up
    EXPECT_NEAR(normal.x, 0.0f, 0.01f);
    EXPECT_NEAR(normal.y, 1.0f, 0.01f);
    EXPECT_NEAR(normal.z, 0.0f, 0.01f);
}

TEST(HeightfieldTests, ComputeNormal_Slope)
{
    HeightfieldData hf(5, 5, 0.0f);
    // Create a slope along X: each column increases
    for (uint32 z = 0; z < 5; ++z)
        for (uint32 x = 0; x < 5; ++x)
            hf.SetSample(x, z, static_cast<float32>(x) * 0.5f);

    auto normal = hf.ComputeNormal(2, 2, 1.0f, 1.0f);
    // Normal should tilt away from the slope (negative X component)
    EXPECT_LT(normal.x, 0.0f);
    EXPECT_GT(normal.y, 0.0f);
}

TEST(HeightfieldTests, GetMinMax_Region)
{
    HeightfieldData hf(5, 5, 0.0f);
    hf.SetSample(1, 1, 10.0f);
    hf.SetSample(2, 2, -5.0f);

    float32 minH = 0, maxH = 0;
    hf.GetMinMax(0, 0, 3, 3, minH, maxH);
    EXPECT_FLOAT_EQ(minH, -5.0f);
    EXPECT_FLOAT_EQ(maxH, 10.0f);
}

TEST(HeightfieldTests, FillWithNoise_ProducesVariation)
{
    HeightfieldData hf(33, 33, 0.0f);
    hf.FillWithNoise(0.02f, 1.0f, 4, 42);

    float minVal = 1e9f, maxVal = -1e9f;
    for (uint32 z = 0; z < 33; ++z)
    {
        for (uint32 x = 0; x < 33; ++x)
        {
            float v = hf.GetSample(x, z);
            minVal = std::min(minVal, v);
            maxVal = std::max(maxVal, v);
        }
    }
    // Noise should produce variation
    EXPECT_LT(minVal, maxVal);
    // Values should be in [0,1] range
    EXPECT_GE(minVal, 0.0f);
    EXPECT_LE(maxVal, 1.0f);
}

TEST(HeightfieldTests, FillRegionWithNoise_MatchesFullFillInRegion)
{
    HeightfieldData full(33, 33, 0.0f);
    full.FillWithNoise(4.0f, 1.0f, 5, 42);

    constexpr int32 kMinX = 8, kMinZ = 5, kMaxX = 20, kMaxZ = 17;
    HeightfieldData region(33, 33, -1.0f);
    region.FillRegionWithNoise(4.0f, 1.0f, kMinX, kMinZ, kMaxX, kMaxZ, 5, 42);

    for (uint32 z = 0; z < 33; ++z)
    {
        for (uint32 x = 0; x < 33; ++x)
        {
            const bool inRegion = static_cast<int32>(x) >= kMinX && static_cast<int32>(x) <= kMaxX &&
                                  static_cast<int32>(z) >= kMinZ && static_cast<int32>(z) <= kMaxZ;
            if (inRegion)
                EXPECT_EQ(region.GetSample(x, z), full.GetSample(x, z))
                    << "region fill diverged from full fill at (" << x << ", " << z << ")";
            else
                EXPECT_EQ(region.GetSample(x, z), -1.0f)
                    << "region fill touched sample outside region at (" << x << ", " << z << ")";
        }
    }
}

namespace
{
// The distinct values of 1,001 world-space noise samples 1 mm apart along X, in a frame at `anchor` on both axes.
// The line starts 3.3 m into the frame: at a lattice node of every octave, as the frame's origin is, the slope is 0.
std::size_t DistinctNoiseValuesOverOneMeter(float32 anchor)
{
    constexpr uint32 kSamples = 1001;
    HeightfieldData field(kSamples, 2, 0.0f);
    field.FillRegionWithNoiseWorldSpace(TerrainNoiseStack{}, anchor, anchor, 3.3f, 3.3f, 1.0f, 1.0f, 0, 0,
                                        static_cast<int32>(kSamples) - 1, 0, 0.0f);
    std::set<float32> values;
    for (uint32 x = 0; x < kSamples; ++x)
        values.insert(field.GetSample(x, 0));
    return values.size();
}
} // namespace

// The base noise keeps its detail far from the origin: 1 mm steps give distinct values, as they do at the origin.
// A 32-bit world argument has a step of 7.8 mm at 100 km, 62.5 mm at 1,000 km and 0.5 m at an Earth radius.
TEST(HeightfieldTests, WorldSpaceNoiseFarFromTheOriginKeepsItsMillimeterDetail)
{
    constexpr std::size_t kMinDistinct = 990;
    EXPECT_GE(DistinctNoiseValuesOverOneMeter(0.0f), kMinDistinct) << "the instrument: the origin itself";
    // Whole sectors of 1,024 m near 100 km, 1,000 km and the Earth's radius.
    for (const float32 anchor : {98.0f * 1024.0f, 977.0f * 1024.0f, 6222.0f * 1024.0f})
        EXPECT_GE(DistinctNoiseValuesOverOneMeter(anchor), kMinDistinct) << "anchor " << anchor << " m";
}

// The row crosses cell boundaries in both directions and repeats a clamped page edge.
TEST(HeightfieldTests, AWorldNoiseRowMatchesIndividualSamplesAcrossCellsAndOctaves)
{
    const TerrainNoiseStack stack = TerrainNoiseStack::ForTerrainSize(16384.0f, TerrainNoiseStack::kRuggedGain);
    const TerrainNoiseFrame frame(stack, {6371328.0f, -6371328.0f});
    constexpr std::array kPositions{-500.25f, -500.25f, -498.0f, -1.0f, 0.0f, 0.125f, 31.25f, 510.0f, -2.0f};
    std::array<float32, kPositions.size()> row{};
    for (const float32 band : {0.0f, 15.625f, 31.5f, 4096.0f})
    {
        constexpr float32 kWorldZ = -133.75f;
        ASSERT_TRUE(SampleWorldSpaceNoiseRow(frame, kPositions, kWorldZ, band, row));
        for (std::size_t i = 0; i < row.size(); ++i)
        {
            const float32 expected = SampleWorldSpaceNoise(frame, {kPositions[i], kWorldZ}, band);
            EXPECT_EQ(std::bit_cast<uint32>(row[i]), std::bit_cast<uint32>(expected)) << i << " at band " << band;
        }
    }
    const auto before = row;
    EXPECT_FALSE(SampleWorldSpaceNoiseRow(frame, {}, 0.0f, 0.0f, row));
    EXPECT_EQ(row, before);
}

// A default frame is the world frame of the default stack: it holds an anchor for each of the stack's octaves.
TEST(HeightfieldTests, ADefaultNoiseFrameSamplesAsTheWorldFrameOfTheDefaultStack)
{
    const TerrainNoiseFrame defaultFrame;
    const TerrainNoiseFrame worldFrame(TerrainNoiseStack{}, {0.0f, 0.0f});
    EXPECT_EQ(SampleWorldSpaceNoise(defaultFrame, {137.25f, -411.5f}),
              SampleWorldSpaceNoise(worldFrame, {137.25f, -411.5f}));
}

TEST(HeightfieldTests, FillRegionWithNoise_ClampsOutOfRangeRegion)
{
    HeightfieldData full(17, 17, 0.0f);
    full.FillWithNoise(4.0f, 1.0f, 4, 7);

    HeightfieldData region(17, 17, 0.0f);
    region.FillRegionWithNoise(4.0f, 1.0f, -10, -10, 100, 100, 4, 7);

    for (uint32 z = 0; z < 17; ++z)
        for (uint32 x = 0; x < 17; ++x)
            EXPECT_EQ(region.GetSample(x, z), full.GetSample(x, z));
}

TEST(HeightfieldTests, NoiseRegionsEntirelyBeforeEitherAxisLeaveTheFieldUntouched)
{
    HeightfieldData field(3, 3, -1.0f);
    for (const bool beforeX : {true, false})
    {
        const int32 maxX = beforeX ? -2 : 1;
        const int32 maxZ = beforeX ? 1 : -2;
        field.FillRegionWithNoise(4.0f, 1.0f, -3, -3, maxX, maxZ);
        field.FillRegionWithNoiseWorldSpace(TerrainNoiseStack{}, 0.0f, 0.0f, 0.0f, 0.0f, 2.0f, 2.0f,
                                            -3, -3, maxX, maxZ, 0.0f);
    }
    for (uint32 z = 0; z < field.GetHeight(); ++z)
        for (uint32 x = 0; x < field.GetWidth(); ++x)
            EXPECT_EQ(field.GetSample(x, z), -1.0f);
}
