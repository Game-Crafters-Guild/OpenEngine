#include "Noise/Gradient/GradientCurl3DRow.h"

#include "NoiseGoldenSweep.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

using GameEngine::Mathematics::Float8;
using GameEngine::Mathematics::Uint32x8;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::Vector3Int;
using GameEngine::Noise::GradientCurl3D;
using GameEngine::Noise::GradientCurl3DRow;
using namespace GameEngine::Noise::Testing;

namespace
{
constexpr std::size_t kLanes = Float8::kLaneCount;

struct LatticePoint
{
    Vector3 Point;
    Vector3Int Offset;
};

struct RowComparison
{
    std::uint32_t Samples = 0;
    std::uint32_t NonZeroSamples = 0;
    std::uint32_t DifferentSamples = 0;
    // The first sample whose bits differ.
    LatticePoint FirstDifferent;
};

// Samples `points` in rows of eight and compares each lane with the scalar form, bit for bit.
void CompareRows(const std::vector<LatticePoint>& points, std::uint32_t seed, RowComparison& comparison)
{
    for (std::size_t first = 0; first + kLanes <= points.size(); first += kLanes)
    {
        std::array<std::array<float, kLanes>, 3> planes{};
        std::array<std::array<std::uint32_t, kLanes>, 3> offsets{};
        for (std::size_t axis = 0; axis < 3; ++axis)
            for (std::size_t lane = 0; lane < kLanes; ++lane)
            {
                planes[axis][lane] = points[first + lane].Point[axis];
                offsets[axis][lane] = static_cast<std::uint32_t>(points[first + lane].Offset[axis]);
            }
        const auto row = GradientCurl3DRow(
            {Float8::Load(planes[0]), Float8::Load(planes[1]), Float8::Load(planes[2])},
            {Uint32x8::Load(offsets[0]), Uint32x8::Load(offsets[1]), Uint32x8::Load(offsets[2])}, seed);
        for (std::size_t axis = 0; axis < 3; ++axis)
            row[axis].Store(planes[axis]);
        for (std::size_t lane = 0; lane < kLanes; ++lane)
        {
            const LatticePoint& point = points[first + lane];
            const Vector3 expected = GradientCurl3D(point.Point, point.Offset, seed);
            bool same = true;
            for (std::size_t axis = 0; axis < 3; ++axis)
                same = same && std::bit_cast<std::uint32_t>(planes[axis][lane]) ==
                                   std::bit_cast<std::uint32_t>(expected[axis]);
            if (!same && comparison.DifferentSamples == 0)
                comparison.FirstDifferent = point;
            comparison.Samples += 1;
            comparison.NonZeroSamples += expected.LengthSquared() > 0.0f ? 1u : 0u;
            comparison.DifferentSamples += same ? 0u : 1u;
        }
    }
}

void ExpectSameBits(const RowComparison& comparison)
{
    const Vector3& point = comparison.FirstDifferent.Point;
    const Vector3Int& offset = comparison.FirstDifferent.Offset;
    EXPECT_EQ(comparison.DifferentSamples, 0u)
        << "of " << comparison.Samples << " samples; the first is (" << point.x << ", " << point.y << ", " << point.z
        << ") with the offset (" << offset.x << ", " << offset.y << ", " << offset.z << ")";
}
} // namespace

// The golden sweep's coordinates and seeds, with a third axis and a lattice offset that differ from lane to lane.
TEST(GradientCurl3DRow, EachLaneHasTheBitsOfTheScalarFormOverTheGoldenSweep)
{
    std::vector<LatticePoint> points;
    for (int i = 0; i < kCoordSteps; ++i)
        for (int j = 0; j < kCoordSteps; ++j)
            points.push_back({{kCoordOrigin + static_cast<float>(i) * kCoordStepX,
                               0.29f * static_cast<float>(i + j) - 9.0f,
                               kCoordOrigin + static_cast<float>(j) * kCoordStepZ},
                              {(i * j) % 7 - 3, i * 131 - 4000, -j}});
    RowComparison comparison;
    for (const std::uint32_t seed : kSeeds)
        CompareRows(points, seed, comparison);
    ExpectSameBits(comparison);
    EXPECT_EQ(comparison.Samples, static_cast<std::uint32_t>(kCoordSteps * kCoordSteps * kSeedCount));
    EXPECT_GT(comparison.NonZeroSamples, comparison.Samples * 9u / 10u) << "positive control: the field is not flat";
}

// Every triple of coordinates where a cell split can go wrong: the zeros, cell borders, the 256-cell wrap from both
// sides, subnormals, coordinates with no fraction left, the largest floats, infinity and NaN. A non-finite lane is
// zero and leaves its neighbors as they are. Each point has its own cells: the field is zero by chance in some.
TEST(GradientCurl3DRow, EachLaneHasTheBitsOfTheScalarFormAtTheEdgesOfTheRange)
{
    using Limits = std::numeric_limits<float>;
    constexpr float kCoordinates[] = {
        0.0f, -0.0f, 0.5f, -0.5f, 1.0f, -1.0f, 0.99999994f, 255.99998f, -255.99998f, 256.0f, -256.0f, 256.00003f,
        -1e-10f, -1e-39f, Limits::denorm_min(), -Limits::denorm_min(), -511.75f, 70000.25f, -70000.25f, 16777216.0f,
        3e9f, -3e9f, Limits::max(), -Limits::max(), Limits::infinity(), -Limits::infinity(), Limits::quiet_NaN()};
    std::vector<LatticePoint> points;
    for (const float x : kCoordinates)
        for (const float y : kCoordinates)
            for (const float z : kCoordinates)
            {
                const auto index = static_cast<std::int32_t>(points.size());
                points.push_back({{x, y, z}, {index, std::numeric_limits<std::int32_t>::min() + index, 255 - index}});
            }
    while (points.size() % kLanes != 0)
        points.push_back({{0.3f, 0.6f, 0.9f}, {}});
    RowComparison comparison;
    CompareRows(points, 42u, comparison);
    ExpectSameBits(comparison);
    EXPECT_GT(comparison.NonZeroSamples, comparison.Samples / 4u) << "positive control: finite lanes have a field";
    EXPECT_LT(comparison.NonZeroSamples, comparison.Samples) << "positive control: non-finite lanes are zero";
}
