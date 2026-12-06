#include <gtest/gtest.h>

#include "Mathematics/Vector3F64.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "TerrainECS/Planet/PlanetChart.h"
#include "TerrainECS/Planet/PlanetPageRequester.h"
#include "Planet/PlanetPageBodyFill.h"
#include "TerrainECS/SurfaceHeightQuery.h"

#include <algorithm>
#include <cmath>
#include <vector>

// Oracles for the planet page body fill (design page-streaming-planets-r4-colliders 6): each sample of
// a body, placed in its chart frame, lies on the surface the pages draw.

using namespace GameEngine;
using namespace GameEngine::TerrainECS;

namespace
{

// A planet's radius, its level-0 samples a face side, and the page whose body a test fills.
struct BodyPlanet
{
    float64 Radius = 0.0;
    uint32 FaceSamples = 0;
    PageStreaming::PageAddress Page;
};

// The 2 km default planet, with a body one page off its chart's center, on face +Z, away from the face edges.
constexpr BodyPlanet kSmallPlanet{2000.0, 6337, {4, 0, 24, 25}};
// The drawn surface may differ from a body sample of the 2 km planet by this much, in meters.
constexpr float64 kSurfaceTolerance = 0.01;
// The same bound on a 600 km and on an Earth-radius planet, in meters.
constexpr float64 kFarSurfaceTolerance = 0.001;

// A planet of `radius` at a 2 m level-0 texel, with a body on face +Z at 0.7 and 0.6 of its side, where
// each component of a sample's direction is far from zero.
BodyPlanet LargePlanet(float64 radius)
{
    const uint32 faceSamples = PlanetFaceSamples(radius, 2.0f);
    const PlanetChartLayout layout = ComputePlanetChartLayout(radius, faceSamples);
    return BodyPlanet{radius, faceSamples,
                      {4, 0, layout.PagesPerSide * 7u / 10u, layout.PagesPerSide * 6u / 10u}};
}

// Page heights linear in the face lattice coordinates about (OriginX, OriginZ): the bilinear page read
// reproduces them exactly, so the drawn surface is known at any direction.
struct LatticeHeights
{
    float64 Base = 0.0;
    float64 PerX = 0.0;
    float64 PerZ = 0.0;
    float64 OriginX = 0.5 * (kSmallPlanet.FaceSamples - 1);
    float64 OriginZ = 0.5 * (kSmallPlanet.FaceSamples - 1);

    float64 At(float64 x, float64 z) const
    {
        return Base + PerX * (x - OriginX) + PerZ * (z - OriginZ);
    }
};

PlanetPageBodyInput MakeBodyInput(const BodyPlanet& planet, const LatticeHeights& heights)
{
    PlanetPageBodyInput input;
    input.Layout = ComputePlanetChartLayout(planet.Radius, planet.FaceSamples);
    input.ReferenceRadius = planet.Radius;
    input.Page = planet.Page;
    std::vector<PageStreaming::PageAddress> reads;
    AppendPlanetPageBodyReads(input.Layout, planet.Radius, planet.Page.Face, planet.Page.X, planet.Page.Z, reads);
    constexpr uint32 kStride = PageStreaming::kPageStrideSamples;
    constexpr uint32 kOwned = PageStreaming::kPageOwnedSamples;
    constexpr uint32 kApron = PageStreaming::kPageApronSamples;
    for (const PageStreaming::PageAddress& address : reads)
    {
        PlanetPageBodyPage& page = input.Pages.emplace_back();
        page.Address = address;
        page.Heights.resize(PageStreaming::kPageSampleCount);
        for (uint32 z = 0; z < kStride; ++z)
            for (uint32 x = 0; x < kStride; ++x)
            {
                const float64 faceX = static_cast<float64>(address.X * kOwned + x) - kApron;
                const float64 faceZ = static_cast<float64>(address.Z * kOwned + z) - kApron;
                page.Heights[static_cast<size_t>(z) * kStride + x] = static_cast<float32>(heights.At(faceX, faceZ));
            }
    }
    return input;
}

// A body sample's planet-local point: the plane point of grid sample (column, row) moved `height`
// meters along the chart's Up.
Mathematics::Vector3F64 BodySamplePoint(const PlanetChart& chart, const PlanetPageBodyRect& rect, float64 radius,
                                        uint32 column, uint32 row, float64 height)
{
    constexpr float64 kLast = kFinestPageGridSamples - 1u;
    const float64 x = rect.MinX + rect.SizeX * column / kLast;
    const float64 z = rect.MinZ + rect.SizeZ * row / kLast;
    return chart.Up * (radius + height) + chart.TangentX * x + chart.TangentZ * z;
}

std::vector<float32> FillBody(const PlanetPageBodyInput& input)
{
    std::vector<float32> samples(static_cast<size_t>(kFinestPageGridSamples) * kFinestPageGridSamples);
    EXPECT_TRUE(FillPlanetPageBody(input, samples));
    return samples;
}

// The worst distance, in meters, of a body sample of `planet` from the surface `heights` draws, each
// sample measured at its own exact direction.
float64 WorstDistanceFromTheDrawnSurface(const BodyPlanet& planet, const LatticeHeights& heights)
{
    const PlanetPageBodyInput input = MakeBodyInput(planet, heights);
    const std::vector<float32> samples = FillBody(input);
    const PageStreaming::PageAddress& page = planet.Page;
    const PlanetChart chart = MakePlanetChartOfPage(input.Layout, planet.Radius, page.Face, page.X, page.Z);
    const PlanetPageBodyRect rect = PlanetPageBodyRectOf(input.Layout, planet.Radius, chart, page.X, page.Z);
    float64 worst = 0.0;
    for (uint32 row = 0; row < kFinestPageGridSamples; ++row)
        for (uint32 column = 0; column < kFinestPageGridSamples; ++column)
        {
            const float64 height = samples[static_cast<size_t>(row) * kFinestPageGridSamples + column];
            const Mathematics::Vector3F64 point = BodySamplePoint(chart, rect, planet.Radius, column, row, height);
            const PageStreaming::PageFacePoint facePoint =
                PageStreaming::EqualAngleFacePointOf(point, planet.FaceSamples);
            EXPECT_EQ(facePoint.Face, page.Face);
            worst = std::max(worst, std::abs(point.Length() - planet.Radius - heights.At(facePoint.X, facePoint.Z)));
        }
    return worst;
}

bool IsBodyPage(const PlanetPageBodyPage& page)
{
    return page.Address == kSmallPlanet.Page;
}

} // namespace

// A planet of constant height H draws a sphere of radius R + H: every body sample lies on it.
TEST(PlanetPageBody, SamplesLieOnTheSphereOfAConstantHeight)
{
    constexpr float64 kHeight = 35.0;
    const PlanetPageBodyInput input = MakeBodyInput(kSmallPlanet, LatticeHeights{kHeight, 0.0, 0.0});
    const std::vector<float32> samples = FillBody(input);
    const PageStreaming::PageAddress& page = kSmallPlanet.Page;
    const PlanetChart chart = MakePlanetChartOfPage(input.Layout, kSmallPlanet.Radius, page.Face, page.X, page.Z);
    const PlanetPageBodyRect rect = PlanetPageBodyRectOf(input.Layout, kSmallPlanet.Radius, chart, page.X, page.Z);
    float64 worst = 0.0;
    for (uint32 row = 0; row < kFinestPageGridSamples; ++row)
        for (uint32 column = 0; column < kFinestPageGridSamples; ++column)
        {
            const float64 height = samples[static_cast<size_t>(row) * kFinestPageGridSamples + column];
            const float64 length = BodySamplePoint(chart, rect, kSmallPlanet.Radius, column, row, height).Length();
            worst = std::max(worst, std::abs(length - kSmallPlanet.Radius - kHeight));
        }
    EXPECT_LT(worst, kSurfaceTolerance) << "worst distance from the sphere of radius R + H, meters";
}

// On a sloped surface, each body sample lies on the drawn surface at its own direction within 1 cm: the
// height at a plane point is read where the sample's line meets the surface, not under the plane point.
TEST(PlanetPageBody, SamplesLieOnTheDrawnSurfaceWithinOneCentimeter)
{
    EXPECT_LT(WorstDistanceFromTheDrawnSurface(kSmallPlanet, LatticeHeights{40.0, 0.12, -0.08}), kSurfaceTolerance)
        << "worst distance from the drawn surface, meters";
}

// The body samples of a 600 km planet and of an Earth-radius planet lie on the drawn surface within a
// millimeter: the fill reads each sample's height at its direction in double, so a 32-bit direction's
// error of up to 2^-25 R along the ground (18 mm at 600 km) does not move it on a slope.
TEST(PlanetPageBody, SamplesOfA600KilometerAndAnEarthRadiusPlanetLieOnTheDrawnSurfaceWithinOneMillimeter)
{
    for (const float64 radius : {600000.0, 6371000.0})
    {
        const BodyPlanet planet = LargePlanet(radius);
        ASSERT_GT(planet.FaceSamples, 0u) << "radius " << radius;
        constexpr float64 kHalfPage = 0.5 * PageStreaming::kPageOwnedSamples;
        const float64 originX = planet.Page.X * PageStreaming::kPageOwnedSamples + kHalfPage;
        const float64 originZ = planet.Page.Z * PageStreaming::kPageOwnedSamples + kHalfPage;
        const LatticeHeights heights{40.0, 0.5, -0.3, originX, originZ};
        EXPECT_LT(WorstDistanceFromTheDrawnSurface(planet, heights), kFarSurfaceTolerance)
            << "worst distance from the drawn surface, meters, at radius " << radius;
    }
}

// A body whose reads lack a page it needs is not filled.
TEST(PlanetPageBody, FillRefusesAMissingPage)
{
    PlanetPageBodyInput input = MakeBodyInput(kSmallPlanet, LatticeHeights{10.0, 0.0, 0.0});
    std::erase_if(input.Pages, IsBodyPage);
    std::vector<float32> samples(static_cast<size_t>(kFinestPageGridSamples) * kFinestPageGridSamples);
    EXPECT_FALSE(FillPlanetPageBody(input, samples));
}
