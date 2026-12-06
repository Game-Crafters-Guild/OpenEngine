// The planet's generated surface pages: the splat and the normal from the composed height window and
// the rule rows, on six faces, with the apron equal to the neighbor face's owned texel.

#include <gtest/gtest.h>

#include "CBTTerrain/CBTPlanetShading.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Mathematics/CubeFaces.h"
#include "Mathematics/Transcendental.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "PageStreaming/PageLoader.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "TerrainECS/Planet/PlanetPageRequester.h"
#include "TerrainECS/Planet/PlanetSurfacePageProvider.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainDefaultSurfaceRules.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainRuleNoise.h"
#include "TerrainECS/TerrainSplatComposite.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceRuleEval.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <memory>
#include <numbers>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::PageStreaming;
using namespace GameEngine::TerrainECS;

namespace
{

constexpr float64 kRadius = 2000.0;
constexpr uint32 kFaceSamples = 2u * kPageOwnedSamples + 1u;
constexpr uint32 kMargin = kPageSurfaceWindowMarginSamples;
const uint32 kNormalStride = PageStrideTexels(PageFieldFormat::Bc5);
const uint32 kNormalApron = (kNormalStride - kPageOwnedSamples) / 2u;

float32 Relief(const Mathematics::Vector3& d, float32)
{
    return 40.0f * std::sin(7.0f * d.x) * std::cos(5.0f * d.y) + 25.0f * std::sin(9.0f * d.z + 1.0f);
}

// Ridges about 60 m apart and up to 18 m high, flat on the crests and steep between them, so the rock
// slope row changes within one level-0 sample. Math::Sin and Math::Cos give the same bits on every
// platform, so the relief does not depend on the C library.
float32 SteepRelief(const Mathematics::Vector3& d, float32)
{
    return 12.0f * Math::Sin(210.0f * d.x) * Math::Cos(190.0f * d.z) + 6.0f * Math::Sin(170.0f * d.y);
}

std::shared_ptr<const GeneratedHeightPageProvider> Heights(
    float32 (*relief)(const Mathematics::Vector3&, float32) = Relief, float64 radius = kRadius,
    uint32 faceSamples = kFaceSamples)
{
    GeneratedPlanetLattice lattice;
    lattice.ReferenceRadius = radius;
    lattice.FaceSamples = faceSamples;
    lattice.HeightRow = [relief](std::span<const Mathematics::Vector3> directions, float32 minResolvedArc,
                                 std::span<float32> outHeights) {
        for (std::size_t i = 0; i < directions.size(); ++i)
            outHeights[i] = relief(directions[i], minResolvedArc);
    };
    lattice.HeightRange = [](const Mathematics::Vector3&, float32, float32) { return PageHeightRange{-70.0f, 70.0f}; };
    return std::make_shared<const GeneratedHeightPageProvider>(std::move(lattice));
}

Components::TerrainSurfaceRulesEffect Rows()
{
    return MakeDefaultPlanetSurfaceRules(-65.0f, 65.0f);
}

// The texel's surface point: `meters` from the origin along `direction` made unit length in double.
Mathematics::WorldPosition SurfacePointAlong(const Mathematics::Vector3& direction, float64 meters)
{
    const Mathematics::Vector3F64 point = Mathematics::Vector3F64(direction).Normalize() * meters;
    return Mathematics::WorldPosition{point.X, point.Y, point.Z};
}

// The rows' composite at a surface point of `position` with world normal `normal`, its remainder
// filled. The lattice is about 12 m at level 0 on this radius, wider than the border width, so a
// row's border box is the texel alone.
std::array<uint8, 4> RowsComposite(const Components::TerrainSurfaceRulesEffect& rows,
                                   const Mathematics::WorldPosition& position, const Mathematics::Vector3& normal)
{
    const TerrainRuleSample sample = MakePlanetRuleSample(position, normal, kRadius, TerrainRuleMeasurements{});
    const auto noise = [&position](float32, float32, float32 frequency, uint32 seed)
    { return PlanetRuleNoiseSample(position, frequency, seed); };
    std::array<uint8, 4> composite{};
    for (uint32 i = 0; i < rows.RuleCount; ++i)
        CompositeSplatTexel(composite.data(), rows.Rules[i].MaterialSlot,
                            EvaluateTerrainSurfaceRuleWeight(rows.Rules[i], sample, noise), rows.Rules[i].Replace);
    FillSplatRemainder(composite.data());
    return composite;
}

struct SurfacePage
{
    std::vector<uint8> Splat;
    std::vector<uint8> Normal;
    PlanetSurfaceWindow Window;
};

// Pages of one provider, each filled once.
class SurfacePages
{
public:
    SurfacePages()
        : m_Provider(Heights(), {}, Rows(), kRadius)
    {
    }

    const SurfacePage& Page(const PageAddress& address)
    {
        SurfacePage& page = m_Pages[address];
        if (page.Splat.empty())
        {
            page.Splat.resize(std::size_t(kPageSampleCount) * 4u);
            page.Normal.resize(std::size_t(kNormalStride) * kNormalStride * 2u);
            EXPECT_TRUE(m_Provider.FillPage(address, page.Splat, page.Normal));
            EXPECT_TRUE(m_Provider.FillWindow(address, page.Window));
        }
        return page;
    }

private:
    PlanetSurfacePageProvider m_Provider;
    std::map<PageAddress, SurfacePage> m_Pages;
};

// The page of a level-0 face coordinate in [-margin, last + margin]: the page whose window holds it.
uint32 PageOf(int64 index)
{
    return static_cast<uint32>(std::clamp<int64>(index, 0, kFaceSamples - 1) / kPageOwnedSamples);
}

// Sample (along, inward) of `side` in face coordinates; a negative inward is past the side.
std::pair<int64, int64> SideSample(PageFaceSide side, int64 along, int64 inward)
{
    const int64 last = kFaceSamples - 1;
    switch (side)
    {
    case PageFaceSide::MinX:
        return {inward, along};
    case PageFaceSide::MaxX:
        return {last - inward, along};
    case PageFaceSide::MinZ:
        return {along, inward};
    case PageFaceSide::MaxZ:
        return {along, last - inward};
    }
    return {0, 0};
}

// The world normal a page's normal sample at face coordinate (x, z) stores, from the face's tangent frame.
Mathematics::Vector3 DecodedNormal(const SurfacePage& page, uint8 face, int64 x, int64 z, const PageAddress& address)
{
    const int64 column = x - int64(address.X) * kPageOwnedSamples + kNormalApron;
    const int64 row = z - int64(address.Z) * kPageOwnedSamples + kNormalApron;
    const uint8* texel = &page.Normal[(std::size_t(row) * kNormalStride + std::size_t(column)) * 2u];
    const float32 lx = texel[0] / 255.0f * 2.0f - 1.0f;
    const float32 lz = texel[1] / 255.0f * 2.0f - 1.0f;
    const float32 ly = std::sqrt(std::max(0.0f, 1.0f - lx * lx - lz * lz));
    const Mathematics::CubeFaceAxes& axes = Mathematics::kCubeFaceAxes[face];
    const std::size_t windowIndex = std::size_t(row - kNormalApron + kMargin) * page.Window.Stride +
                                    std::size_t(column - kNormalApron + kMargin);
    const Mathematics::Vector3& d = page.Window.Directions[windowIndex];
    const float32 sign = static_cast<float32>(axes.XSign);
    const Mathematics::Vector3 faceX(axes.XAxis == 0 ? sign : 0.0f, axes.XAxis == 1 ? sign : 0.0f,
                                     axes.XAxis == 2 ? sign : 0.0f);
    const Mathematics::Vector3 tx = (faceX - d * Mathematics::Vector3::Dot(faceX, d)).Normalize();
    const Mathematics::Vector3 tz = Mathematics::Vector3::Cross(tx, d);
    return tx * lx + d * ly + tz * lz;
}

} // namespace

// Every owned texel of every page of levels 0 and 1 on six faces is the rows' composite at the sample:
// its height from the height page, its direction from the lattice, its normal from the window.
TEST(PlanetSurfacePageProvider, AGeneratedPageIsTheRuleOracleAtEveryLatticePointOnSixFaces)
{
    const std::shared_ptr<const GeneratedHeightPageProvider> heights = Heights();
    SurfacePages pages;
    const Components::TerrainSurfaceRulesEffect rows = Rows();
    std::vector<float32> heightPage(kPageSampleCount);
    uint32 mismatches = 0;
    uint32 compared = 0;
    std::array<uint32, 4> dominant{};
    for (uint8 level : {uint8{0}, uint8{1}})
    {
        const PageStoreLevel& shape = heights->Levels()[level];
        for (uint8 face = 0; face < kPageStoreMaxFaces; ++face)
            for (uint32 pz = 0; pz < shape.PagesZ; ++pz)
                for (uint32 px = 0; px < shape.PagesX; ++px)
                {
                    const PageAddress address{face, level, px, pz};
                    const SurfacePage& page = pages.Page(address);
                    ASSERT_TRUE(heights->FillPage(address, heightPage));
                    for (uint32 r = 0; r < kPageOwnedSamples && pz * kPageOwnedSamples + r < shape.SamplesZ; ++r)
                        for (uint32 c = 0; c < kPageOwnedSamples && px * kPageOwnedSamples + c < shape.SamplesX; ++c)
                        {
                            const uint32 x = (px * kPageOwnedSamples + c) << level;
                            const uint32 z = (pz * kPageOwnedSamples + r) << level;
                            const Mathematics::Vector3 d = EqualAngleSampleDirection(face, x, z, kFaceSamples);
                            const Mathematics::WorldPosition position = SurfacePointAlong(
                                d, kRadius + heightPage[(r + 1u) * kPageStrideSamples + c + 1u]);
                            const Mathematics::Vector3 normal =
                                PlanetWindowNormal(page.Window, c + kMargin, r + kMargin, kRadius);
                            const std::array<uint8, 4> expected = RowsComposite(rows, position, normal);
                            const uint8* texel = &page.Splat[((r + 1u) * kPageStrideSamples + c + 1u) * 4u];
                            mismatches += !std::equal(expected.begin(), expected.end(), texel);
                            ++dominant[std::max_element(texel, texel + 4) - texel];
                            ++compared;
                        }
                }
    }
    EXPECT_EQ(mismatches, 0u) << "of " << compared;
    // The rows paint more than one material over the relief.
    EXPECT_GE(std::count_if(dominant.begin(), dominant.end(), [](uint32 n) { return n > 0u; }), 2);
}

// Every splat texel, the apron included, on every level-0 and level-1 page of six faces is the rows'
// composite with the normal at its own window sample. The relief is steep enough that the normal one
// sample to the side changes the composite, so a splat that reads the wrong normal texel fails.
TEST(PlanetSurfacePageProvider, EverySplatTexelReadsTheNormalAtItsOwnSampleOnSixFaces)
{
    const std::shared_ptr<const GeneratedHeightPageProvider> heights = Heights(SteepRelief);
    const Components::TerrainSurfaceRulesEffect rows = Rows();
    const PlanetSurfacePageProvider provider(heights, {}, rows, kRadius);
    std::vector<uint8> splat(std::size_t(kPageSampleCount) * 4u);
    std::vector<uint8> normal(std::size_t(kNormalStride) * kNormalStride * 2u);
    PlanetSurfaceWindow window;
    uint32 mismatches = 0;
    uint32 compared = 0;
    uint32 sideNormalDiffers = 0;
    for (uint8 level : {uint8{0}, uint8{1}})
    {
        const PageStoreLevel& shape = heights->Levels()[level];
        for (uint8 face = 0; face < kPageStoreMaxFaces; ++face)
            for (uint32 pz = 0; pz < shape.PagesZ; ++pz)
                for (uint32 px = 0; px < shape.PagesX; ++px)
                {
                    const PageAddress address{face, level, px, pz};
                    ASSERT_TRUE(provider.FillPage(address, splat, normal));
                    ASSERT_TRUE(provider.FillWindow(address, window));
                    for (uint32 row = 0; row < kPageStrideSamples; ++row)
                        for (uint32 column = 0; column < kPageStrideSamples; ++column)
                        {
                            const uint32 windowColumn = column + kMargin - kPageApronSamples;
                            const uint32 windowRow = row + kMargin - kPageApronSamples;
                            const std::size_t index = std::size_t(windowRow) * window.Stride + windowColumn;
                            const Mathematics::WorldPosition position =
                                SurfacePointAlong(window.Directions[index], kRadius + window.Heights[index]);
                            const std::array<uint8, 4> expected = RowsComposite(
                                rows, position, PlanetWindowNormal(window, windowColumn, windowRow, kRadius));
                            const uint8* texel = &splat[(std::size_t(row) * kPageStrideSamples + column) * 4u];
                            mismatches += !std::equal(expected.begin(), expected.end(), texel);
                            sideNormalDiffers +=
                                RowsComposite(rows, position,
                                              PlanetWindowNormal(window, windowColumn + 1u, windowRow, kRadius)) !=
                                expected;
                            ++compared;
                        }
                }
    }
    EXPECT_EQ(mismatches, 0u) << "of " << compared;
    EXPECT_GT(sideNormalDiffers, compared / 1000u)
        << "the normal one sample to the side rarely changes the composite: the test proves nothing";
    RecordProperty("SideNormalDiffers", std::to_string(sideNormalDiffers));
}

// Past a face side the splat apron texel is the neighbor face's owned texel bit for bit, and so is the
// window's world normal to the normal plane's apron depth. The normal plane stores the normal in each
// face's tangent frame, so its decoded apron normal equals the neighbor's within the encode.
TEST(PlanetSurfacePageProvider, TheApronIsTheNeighborFacesTexelAcrossEveryFaceEdge)
{
    SurfacePages pages;
    constexpr std::array<PageFaceSide, kPageFaceSides> kSides{PageFaceSide::MinZ, PageFaceSide::MaxZ,
                                                              PageFaceSide::MinX, PageFaceSide::MaxX};
    const int64 last = kFaceSamples - 1;
    uint32 splatMismatches = 0;
    uint32 normalMismatches = 0;
    float32 worstEncoded = 0.0f;
    uint32 compared = 0;
    for (uint8 face = 0; face < kPageStoreMaxFaces; ++face)
        for (PageFaceSide side : kSides)
        {
            const PageFaceEdge edge = PageFaceNeighbor(face, side);
            for (int64 along = kMargin + 1; along < last - kMargin; along += 3)
            {
                const int64 theirs = edge.Reversed ? last - along : along;
                for (int64 depth = 1; depth <= int64(kNormalApron); ++depth)
                {
                    const auto [ownX, ownZ] = SideSample(side, along, -depth);
                    const auto [theirX, theirZ] = SideSample(edge.Side, theirs, depth);
                    const PageAddress own{face, 0, PageOf(ownX), PageOf(ownZ)};
                    const PageAddress their{edge.Face, 0, PageOf(theirX), PageOf(theirZ)};
                    const SurfacePage& ownPage = pages.Page(own);
                    const SurfacePage& theirPage = pages.Page(their);
                    if (depth == 1)
                    {
                        const auto splatTexel = [](const SurfacePage& page, const PageAddress& address, int64 x,
                                                   int64 z) {
                            const int64 column = x - int64(address.X) * kPageOwnedSamples + kPageApronSamples;
                            const int64 row = z - int64(address.Z) * kPageOwnedSamples + kPageApronSamples;
                            return &page.Splat[(std::size_t(row) * kPageStrideSamples + std::size_t(column)) * 4u];
                        };
                        splatMismatches += !std::equal(splatTexel(ownPage, own, ownX, ownZ),
                                                       splatTexel(ownPage, own, ownX, ownZ) + 4,
                                                       splatTexel(theirPage, their, theirX, theirZ));
                    }
                    const auto windowNormal = [](const SurfacePage& page, const PageAddress& address, int64 x,
                                                 int64 z) {
                        return PlanetWindowNormal(page.Window,
                                                  uint32(x - int64(address.X) * kPageOwnedSamples + kMargin),
                                                  uint32(z - int64(address.Z) * kPageOwnedSamples + kMargin), kRadius);
                    };
                    const Mathematics::Vector3 a = windowNormal(ownPage, own, ownX, ownZ);
                    const Mathematics::Vector3 b = windowNormal(theirPage, their, theirX, theirZ);
                    normalMismatches += a.x != b.x || a.y != b.y || a.z != b.z;
                    worstEncoded = std::max(worstEncoded, (DecodedNormal(ownPage, face, ownX, ownZ, own) -
                                                           DecodedNormal(theirPage, edge.Face, theirX, theirZ, their))
                                                              .Length());
                    ++compared;
                }
            }
        }
    EXPECT_GT(compared, 0u);
    EXPECT_EQ(splatMismatches, 0u);
    EXPECT_EQ(normalMismatches, 0u) << "of " << compared;
    // Two Rg8 encodes in different frames: at most two steps of 2/255 on each channel.
    EXPECT_LE(worstEncoded, 0.03f);
    RecordProperty("WorstEncodedApronNormalDifference", std::to_string(worstEncoded));
}

namespace
{

// A planet small enough that its level-0 samples are under a meter apart, so a row's border box
// reaches past its texel, with ridges about 23 m apart and slopes up to about 47 degrees.
constexpr float64 kSmallRadius = 150.0;

float32 SmallRidges(const Mathematics::Vector3& direction, float32)
{
    return 4.0f * std::sin(40.0f * direction.x) * std::cos(37.0f * direction.z) + 2.0f * std::sin(43.0f * direction.y);
}

// The splat texel of the face sample (x, z) on the page at `address`. Each page fills once into `splats`.
const uint8* CachedSplatTexel(const PlanetSurfacePageProvider& provider,
                              FlatMap<PageAddress, std::vector<uint8>>& splats, const PageAddress& address, int64 x,
                              int64 z)
{
    std::vector<uint8>& splat = splats.GetOrInsert(address);
    if (splat.empty())
    {
        splat.resize(std::size_t(kPageSampleCount) * 4u);
        std::vector<uint8> normal(std::size_t(kNormalStride) * kNormalStride * 2u);
        EXPECT_TRUE(provider.FillPage(address, splat, normal));
    }
    const int64 column = x - int64(address.X) * kPageOwnedSamples + kPageApronSamples;
    const int64 row = z - int64(address.Z) * kPageOwnedSamples + kPageApronSamples;
    return &splat[(std::size_t(row) * kPageStrideSamples + std::size_t(column)) * 4u];
}

} // namespace

// Where a row's border box reaches across a cube edge, the splat apron texel is still the neighbor
// face's owned texel bit for bit: both faces average the same samples, in another order.
TEST(PlanetSurfacePageProvider, TheApronIsTheNeighborFacesTexelWhereTheBorderBoxReachesAcrossTheEdge)
{
    const std::shared_ptr<const GeneratedHeightPageProvider> heights = Heights(SmallRidges, kSmallRadius);
    const float32 spacing = static_cast<float32>(0.5 * 3.14159265358979 * kSmallRadius / (kFaceSamples - 1u));
    ASSERT_EQ(SurfaceRuleBorderRadius(spacing), 1u);

    // A hard-edged rock band: any texel between 0 and full rock is the border box's work.
    Components::TerrainSurfaceRulesEffect rows{};
    rows.RuleCount = 2;
    rows.Rules[0].MaterialSlot = 0;
    rows.Rules[0].Replace = true;
    rows.Rules[1].MaterialSlot = 1;
    rows.Rules[1].Replace = true;
    rows.Rules[1].ConditionCount = 1;
    rows.Rules[1].Conditions[0].Kind = Components::TerrainRuleConditionKind::SlopeDegrees;
    rows.Rules[1].Conditions[0].Min = 20.0f;
    rows.Rules[1].Conditions[0].Max = 90.0f;
    rows.Rules[1].Conditions[0].Feather = 0.0f;
    const PlanetSurfacePageProvider provider(heights, {}, rows, kSmallRadius);

    FlatMap<PageAddress, std::vector<uint8>> splats;

    constexpr std::array<PageFaceSide, kPageFaceSides> kSides{PageFaceSide::MinZ, PageFaceSide::MaxZ,
                                                              PageFaceSide::MinX, PageFaceSide::MaxX};
    const int64 last = kFaceSamples - 1;
    uint32 mismatches = 0;
    uint32 compared = 0;
    uint32 partial = 0;
    for (uint8 face = 0; face < kPageStoreMaxFaces; ++face)
        for (PageFaceSide side : kSides)
        {
            const PageFaceEdge edge = PageFaceNeighbor(face, side);
            for (int64 along = kMargin + 1; along < last - kMargin; ++along)
            {
                const auto [ownX, ownZ] = SideSample(side, along, -1);
                const auto [theirX, theirZ] = SideSample(edge.Side, edge.Reversed ? last - along : along, 1);
                const uint8* own =
                    CachedSplatTexel(provider, splats, PageAddress{face, 0, PageOf(ownX), PageOf(ownZ)}, ownX, ownZ);
                const uint8* their = CachedSplatTexel(
                    provider, splats, PageAddress{edge.Face, 0, PageOf(theirX), PageOf(theirZ)}, theirX, theirZ);
                mismatches += !std::equal(own, own + 4, their);
                partial += own[1] > 0u && own[1] < 255u;
                ++compared;
            }
        }
    EXPECT_GT(compared, 0u);
    EXPECT_GT(partial, compared / 20u) << "few apron texels sit on a border: the box is not under test";
    EXPECT_EQ(mismatches, 0u) << "of " << compared;
}

namespace
{

// A planet of 300 m with 2049 samples on a face side: its level-0 samples are 0.23 m apart, so the
// border box reaches the planet's bound of 3 samples at level 0, 2 at level 1, 1 at level 2 and none
// at level 3.
constexpr float64 kPinnedPlanetRadius = 300.0;
constexpr uint32 kPinnedPlanetFaceSamples = 16u * kPageOwnedSamples + 1u;

// The default rows over the steep relief, then an added noise row and an added latitude row that add
// to the texel, and a row of a material past the splat's four channels.
Components::TerrainSurfaceRulesEffect PinnedRows()
{
    using Kind = Components::TerrainRuleConditionKind;
    Components::TerrainSurfaceRulesEffect rows = MakeDefaultPlanetSurfaceRules(-18.0f, 18.0f);
    Components::TerrainSurfaceRule& noise = rows.Rules[rows.RuleCount++];
    noise.MaterialSlot = 2;
    noise.Replace = false;
    noise.ConditionCount = 1;
    noise.Conditions[0].Kind = Kind::Noise;
    noise.Conditions[0].Min = 0.4f;
    noise.Conditions[0].Max = 1.0f;
    noise.Conditions[0].Feather = 0.1f;
    noise.Conditions[0].NoiseFrequency = 0.5f;
    noise.Conditions[0].NoiseSeed = 7u;
    Components::TerrainSurfaceRule& latitude = rows.Rules[rows.RuleCount++];
    latitude.MaterialSlot = 3;
    latitude.Replace = false;
    latitude.ConditionCount = 1;
    latitude.Conditions[0].Kind = Kind::LatitudeDegrees;
    latitude.Conditions[0].Min = 30.0f;
    latitude.Conditions[0].Max = 90.0f;
    latitude.Conditions[0].Feather = 10.0f;
    Components::TerrainSurfaceRule& unwritten = rows.Rules[rows.RuleCount++];
    unwritten.MaterialSlot = 5;
    unwritten.Replace = true;
    unwritten.ConditionCount = 1;
    unwritten.Conditions[0].Kind = Kind::SlopeDegrees;
    unwritten.Conditions[0].Min = 0.0f;
    unwritten.Conditions[0].Max = 90.0f;
    return rows;
}

} // namespace

// The splat and the normal of the corner pages of levels 0 to 3 on six faces, where the border box
// reaches 3, 2, 1 and 0 samples, are pinned: a change of the page fill that changes a byte fails here.
TEST(PlanetSurfacePageProvider, ThePagesOfEveryBorderRadiusArePinned)
{
    constexpr uint64 kPinnedPlanes = 0xcae191fe60018487ull;
    const std::shared_ptr<const GeneratedHeightPageProvider> heights =
        Heights(SteepRelief, kPinnedPlanetRadius, kPinnedPlanetFaceSamples);
    const PlanetSurfacePageProvider provider(heights, {}, PinnedRows(), kPinnedPlanetRadius);
    std::vector<uint8> splat(std::size_t(kPageSampleCount) * 4u);
    std::vector<uint8> normal(std::size_t(kNormalStride) * kNormalStride * 2u);
    uint64 planesHash = Hashing::kFnv1a64OffsetBasis;
    for (uint8 level = 0; level < 4u; ++level)
    {
        const PageStoreLevel& shape = heights->Levels()[level];
        const float32 spacing = static_cast<float32>(0.5 * std::numbers::pi * kPinnedPlanetRadius /
                                                     static_cast<float64>(shape.SamplesX - 1u));
        ASSERT_EQ(std::min(SurfaceRuleBorderRadius(spacing), kPageBlockTexels - kPageApronSamples), 3u - level);
        // The four corner pages of each face: their aprons cross the face edges.
        for (uint8 face = 0; face < kPageStoreMaxFaces; ++face)
            for (const uint32 pz : {0u, shape.PagesZ - 1u})
                for (const uint32 px : {0u, shape.PagesX - 1u})
                {
                    ASSERT_TRUE(provider.FillPage(PageAddress{face, level, px, pz}, splat, normal));
                    planesHash = Hashing::Fnv1a64(splat.data(), splat.size(), planesHash);
                    planesHash = Hashing::Fnv1a64(normal.data(), normal.size(), planesHash);
                }
    }
    EXPECT_EQ(planesHash, kPinnedPlanes) << std::hex << "the pages changed (now 0x" << planesHash
                                         << "): when the change is meant, pin the new value";
}

namespace
{

// The heights of the P-600 scene's planet, made as the page driver makes them: 600 km, 2 samples a
// meter, relief of amplitude 4,000 m, frequency 6 and 4 octaves.
struct P600Planet
{
    static constexpr float64 kRadius = 600000.0;
    static constexpr float32 kTexel = 0.5f;
    Components::TerrainPlanetRelief Relief{4000.0f, 6.0f, 4u};
    std::shared_ptr<const GeneratedHeightPageProvider> Heights;

    P600Planet()
    {
        GeneratedPlanetLattice lattice;
        lattice.ReferenceRadius = kRadius;
        lattice.FaceSamples = PlanetFaceSamples(kRadius, kTexel);
        lattice.HeightRow = [relief = Relief](std::span<const Mathematics::Vector3> directions, float32 minResolvedArc,
                                              std::span<float32> outHeights) {
            CBTTerrain::PlanetReliefRow(directions, relief.Amplitude, relief.Frequency, relief.Octaves,
                                        minResolvedArc, outHeights);
        };
        lattice.HeightRange = [relief = Relief](const Mathematics::Vector3& direction, float32 chord,
                                                float32 minResolvedArc) {
            const CBTTerrain::PlanetReliefRange range =
                CBTTerrain::PlanetReliefRangeNear(direction.x, direction.y, direction.z, chord, relief.Amplitude,
                                                  relief.Frequency, relief.Octaves, minResolvedArc);
            return PageHeightRange{range.Min, range.Max};
        };
        Heights = std::make_shared<const GeneratedHeightPageProvider>(std::move(lattice));
    }
};

} // namespace

// The splat and the normal of the P-600 planet's corner pages at levels 0 to 2, with the rows that
// every planet streams, are pinned. The border box reaches 2, 1 and 0 samples there.
TEST(PlanetSurfacePageProvider, TheP600PagesOfEveryBorderRadiusArePinned)
{
    constexpr uint64 kPinnedPlanes = 0xeddbab92834f0c05ull;
    const P600Planet planet;
    const TerrainHeightRangeMeters range = PlanetHeightRangeMeters(planet.Relief);
    const PlanetSurfacePageProvider provider(planet.Heights, {}, MakeDefaultPlanetSurfaceRules(range.Min, range.Max),
                                             P600Planet::kRadius);
    std::vector<uint8> splat(std::size_t(kPageSampleCount) * 4u);
    std::vector<uint8> normal(std::size_t(kNormalStride) * kNormalStride * 2u);
    uint64 planesHash = Hashing::kFnv1a64OffsetBasis;
    for (uint8 level = 0; level < 3u; ++level)
    {
        const PageStoreLevel& shape = planet.Heights->Levels()[level];
        const float32 spacing = static_cast<float32>(0.5 * std::numbers::pi * P600Planet::kRadius /
                                                     static_cast<float64>(shape.SamplesX - 1u));
        ASSERT_EQ(SurfaceRuleBorderRadius(spacing), 2u - level);
        for (uint8 face = 0; face < kPageStoreMaxFaces; ++face)
            for (const uint32 pz : {0u, shape.PagesZ - 1u})
                for (const uint32 px : {0u, shape.PagesX - 1u})
                {
                    ASSERT_TRUE(provider.FillPage(PageAddress{face, level, px, pz}, splat, normal));
                    planesHash = Hashing::Fnv1a64(splat.data(), splat.size(), planesHash);
                    planesHash = Hashing::Fnv1a64(normal.data(), normal.size(), planesHash);
                }
    }
    EXPECT_EQ(planesHash, kPinnedPlanes) << std::hex << "the pages changed (now 0x" << planesHash
                                         << "): when the change is meant, pin the new value";
}

namespace
{

// The splat, then the normal channels, of page `address` of `planes`.
std::vector<uint8> FilledPlanes(const GeneratedPagePlanes& planes, const PageAddress& address)
{
    std::vector<uint8> splat(std::size_t(kPageSampleCount) * 4u);
    std::vector<uint8> normal(std::size_t(kNormalStride) * kNormalStride * 2u);
    const std::array<std::span<uint8>, 2> spans = {std::span<uint8>(splat), std::span<uint8>(normal)};
    EXPECT_TRUE(planes.Fill(address, spans));
    splat.insert(splat.end(), normal.begin(), normal.end());
    return splat;
}

} // namespace

// A layer written in place while a provider over it fills a page does not reach that provider's pages:
// the provider fills from its own copy of the layer, so a fill never reads a half-written layer.
TEST(PlanetSurfacePageProvider, ALayerWriteDuringAFillDoesNotReachTheProvidersPages)
{
    const std::shared_ptr<const GeneratedHeightPageProvider> heights = Heights();
    HeightPageLayer layer(kPageStoreMaxFaces, heights->Levels());
    const PageSampleRect rect{40u, 40u, 90u, 90u};
    const std::size_t rectSamples = std::size_t(rect.MaxX - rect.MinX + 1u) * (rect.MaxZ - rect.MinZ + 1u);
    layer.WriteLevel0(0u, rect, std::vector<float32>(rectSamples, 30.0f));
    const std::array<const HeightPageLayer*, 1> layers = {&layer};
    const auto provider = std::make_shared<const PlanetSurfacePageProvider>(heights, layers, Rows(), kRadius);
    const std::shared_ptr<const GeneratedPagePlanes> planes = PlanetSurfacePageProvider::MakePagePlanes(provider);
    ASSERT_EQ(planes->FaceCount, kPageStoreMaxFaces);
    ASSERT_EQ(planes->Levels.size(), heights->Levels().size());

    const PageAddress address{0u, 0u, 0u, 0u};
    const std::vector<uint8> before = FilledPlanes(*planes, address);

    // A sloped ramp in place of the bump: the slope and the normals of the page change.
    std::vector<float32> ramp(rectSamples);
    for (std::size_t i = 0; i < ramp.size(); ++i)
        ramp[i] = 2.0f * static_cast<float32>(i % (rect.MaxX - rect.MinX + 1u));
    layer.WriteLevel0(0u, rect, ramp);
    EXPECT_EQ(FilledPlanes(*planes, address), before) << "a write to the live layer reached a fill of the provider made before it";

    const std::array<const HeightPageLayer*, 1> written = {&layer};
    const auto after = std::make_shared<const PlanetSurfacePageProvider>(heights, written, Rows(), kRadius);
    EXPECT_NE(FilledPlanes(*PlanetSurfacePageProvider::MakePagePlanes(after), address), before)
        << "the write does not change the page: the test proves nothing";
}

// Each window sample has the sample direction of its face sample (the neighbor face's past a side, the
// corner sample past a cube corner) and the relief at that direction, bit for bit, on every page of six
// faces. The test records the FNV-1a 64 of the planes of all pages as PlanesFnv1a64.
TEST(PlanetSurfacePageProvider, TheWindowIsTheReliefAtEachSampleDirectionOnSixFaces)
{
    const std::shared_ptr<const GeneratedHeightPageProvider> heights = Heights();
    SurfacePages pages;
    uint32 mismatches = 0;
    uint32 compared = 0;
    uint64 planesHash = Hashing::kFnv1a64OffsetBasis;
    for (uint8 level : {uint8{0}, uint8{1}})
    {
        const PageStoreLevel& shape = heights->Levels()[level];
        for (uint8 face = 0; face < kPageStoreMaxFaces; ++face)
            for (uint32 pz = 0; pz < shape.PagesZ; ++pz)
                for (uint32 px = 0; px < shape.PagesX; ++px)
                {
                    const PageAddress address{face, level, px, pz};
                    const SurfacePage& page = pages.Page(address);
                    const int64 firstX = int64{px} * kPageOwnedSamples - kMargin;
                    const int64 firstZ = int64{pz} * kPageOwnedSamples - kMargin;
                    for (uint32 row = 0; row < page.Window.Stride; ++row)
                        for (uint32 column = 0; column < page.Window.Stride; ++column)
                        {
                            const PageFaceSample sample =
                                PageCubeWindowSampleAt(face, firstX + column, firstZ + row, shape.SamplesX, kMargin);
                            const Mathematics::Vector3 expected =
                                EqualAngleSampleDirection(sample.Face, sample.X << level, sample.Z << level, kFaceSamples);
                            const std::size_t index = std::size_t(row) * page.Window.Stride + column;
                            const Mathematics::Vector3& direction = page.Window.Directions[index];
                            mismatches += direction.x != expected.x || direction.y != expected.y ||
                                          direction.z != expected.z || page.Window.Heights[index] != Relief(expected, 0.0f);
                            ++compared;
                        }
                    planesHash = Hashing::Fnv1a64(page.Splat.data(), page.Splat.size(), planesHash);
                    planesHash = Hashing::Fnv1a64(page.Normal.data(), page.Normal.size(), planesHash);
                }
    }
    EXPECT_EQ(mismatches, 0u) << "of " << compared;
    RecordProperty("PlanesFnv1a64", std::to_string(planesHash));
}

namespace
{

// A planet of 600 km (0.45 m between level-0 samples) and one of Earth's radius (4.8 m between them).
constexpr std::array<float64, 2> kSmoothSphereRadii = {600000.0, 6371000.0};
constexpr uint32 kSmoothSphereFaceSamples = (1u << 21u) + 1u;
// An interior level-0 page, far from the face edges: a face side holds 16,384 pages.
constexpr uint32 kSmoothSpherePageX = 12000u;
constexpr uint32 kSmoothSpherePageZ = 6000u;

// A provider of `rules` over a sphere of `radius` with no relief.
PlanetSurfacePageProvider SmoothSphere(float64 radius, const Components::TerrainSurfaceRulesEffect& rules)
{
    GeneratedPlanetLattice lattice;
    lattice.ReferenceRadius = radius;
    lattice.FaceSamples = kSmoothSphereFaceSamples;
    lattice.HeightRow = [](std::span<const Mathematics::Vector3>, float32, std::span<float32> outHeights)
    { std::fill(outHeights.begin(), outHeights.end(), 0.0f); };
    lattice.HeightRange = [](const Mathematics::Vector3&, float32, float32) { return PageHeightRange{0.0f, 0.0f}; };
    return PlanetSurfacePageProvider(std::make_shared<const GeneratedHeightPageProvider>(std::move(lattice)), {}, rules,
                                     radius);
}

} // namespace

// On a smooth sphere every level-0 window normal is its sample's direction on six faces, at 600 km and at
// Earth's radius. A float32 direction is off unit length by up to 2^-24 (3.6 cm at 600 km): a central
// difference across two samples must not read that as a slope. The test records the worst tilt per radius.
TEST(PlanetSurfacePageProvider, TheWindowNormalOfASmoothSphereIsItsDirectionAtLevelZero)
{
    // 1e-4 radians changes the light of a sun 11.5 degrees above the ground by 0.05 percent.
    constexpr float64 kMaxTilt = 1e-4;
    for (const float64 radius : kSmoothSphereRadii)
    {
        SCOPED_TRACE(radius);
        const PlanetSurfacePageProvider provider = SmoothSphere(radius, Rows());
        PlanetSurfaceWindow window;
        float64 worst = 0.0;
        for (uint8 face = 0; face < kPageStoreMaxFaces; ++face)
        {
            ASSERT_TRUE(provider.FillWindow(PageAddress{face, 0u, kSmoothSpherePageX, kSmoothSpherePageZ}, window));
            for (uint32 row = 1; row + 1u < window.Stride; ++row)
                for (uint32 column = 1; column + 1u < window.Stride; ++column)
                {
                    const Mathematics::Vector3 normal = PlanetWindowNormal(window, column, row, radius);
                    const Mathematics::Vector3& direction = window.Directions[std::size_t(row) * window.Stride + column];
                    worst = std::max(worst, static_cast<float64>((normal - direction).Length()));
                }
        }
        EXPECT_LE(worst, kMaxTilt);
        RecordProperty(std::format("WorstNormalTiltAt{:.0f}m", radius), std::format("{:.3e}", worst));
    }
}

// On a smooth sphere every splat texel lies at the reference radius, so a height rule whose band starts
// 1 cm up with a hard edge gives no weight on six faces. A float32 direction off unit length by up to
// 2^-24 puts a point up to 3.6 cm off the surface at 600 km and 38 cm off at Earth's radius.
TEST(PlanetSurfacePageProvider, AHeightRuleReadsASmoothSphereAtItsRadius)
{
    Components::TerrainSurfaceRulesEffect rules;
    rules.RuleCount = 1u;
    Components::TerrainSurfaceRule& rule = rules.Rules[0];
    rule.MaterialSlot = 1u;
    rule.Replace = true;
    rule.ConditionCount = 1u;
    rule.Conditions[0].Kind = Components::TerrainRuleConditionKind::HeightMeters;
    rule.Conditions[0].Min = 0.01f;
    rule.Conditions[0].Max = 1000.0f;
    std::vector<uint8> splat(std::size_t(kPageSampleCount) * 4u);
    std::vector<uint8> normal(std::size_t(kNormalStride) * kNormalStride * 2u);
    for (const float64 radius : kSmoothSphereRadii)
    {
        SCOPED_TRACE(radius);
        const PlanetSurfacePageProvider provider = SmoothSphere(radius, rules);
        uint32 weighted = 0;
        for (uint8 face = 0; face < kPageStoreMaxFaces; ++face)
        {
            ASSERT_TRUE(provider.FillPage(PageAddress{face, 0u, kSmoothSpherePageX, kSmoothSpherePageZ}, splat, normal));
            for (std::size_t texel = 0; texel < kPageSampleCount; ++texel)
                weighted += splat[texel * 4u + rule.MaterialSlot] != 0u;
        }
        EXPECT_EQ(weighted, 0u) << "of " << 6u * kPageSampleCount;
    }
}

// MEASUREMENT (DISABLED: run with --gtest_also_run_disabled_tests, in Release). Not an assertion: fills 64
// level-0 pages of one face of the 600 km smooth sphere through the page source, warm, five times, and
// records the median nanoseconds of one page fill (the CPU scope Terrain.PlanetSurfacePage).
TEST(PlanetSurfacePageProvider, DISABLED_PageFillTiming)
{
    using Clock = std::chrono::steady_clock;
    constexpr uint32 kPagesOnASide = 8u;
    constexpr uint32 kTimedPasses = 5u;
    const std::shared_ptr<const GeneratedPagePlanes> planes = PlanetSurfacePageProvider::MakePagePlanes(
        std::make_shared<const PlanetSurfacePageProvider>(SmoothSphere(kSmoothSphereRadii[0], Rows())));
    std::vector<uint8> splat(std::size_t(kPageSampleCount) * 4u);
    std::vector<uint8> normal(std::size_t(kNormalStride) * kNormalStride * 2u);
    const std::array<std::span<uint8>, 2> spans = {std::span<uint8>(splat), std::span<uint8>(normal)};
    std::vector<int64> fillNanoseconds;
    fillNanoseconds.reserve(std::size_t(kTimedPasses) * kPagesOnASide * kPagesOnASide);
    // Pass 0 warms the caches and the allocations and is not timed.
    for (uint32 pass = 0; pass <= kTimedPasses; ++pass)
        for (uint32 pz = 0; pz < kPagesOnASide; ++pz)
            for (uint32 px = 0; px < kPagesOnASide; ++px)
            {
                const PageAddress address{0u, 0u, kSmoothSpherePageX + px, kSmoothSpherePageZ + pz};
                const Clock::time_point start = Clock::now();
                ASSERT_TRUE(planes->Fill(address, spans));
                const Clock::duration elapsed = Clock::now() - start;
                if (pass > 0u)
                    fillNanoseconds.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
            }
    const auto middle = fillNanoseconds.begin() + fillNanoseconds.size() / 2u;
    std::nth_element(fillNanoseconds.begin(), middle, fillNanoseconds.end());
    RecordProperty("MedianNanosecondsPerPage", std::to_string(*middle));
    RecordProperty("TimedFills", std::to_string(fillNanoseconds.size()));
}
