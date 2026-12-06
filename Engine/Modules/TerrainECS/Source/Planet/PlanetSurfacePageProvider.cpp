#include "TerrainECS/Planet/PlanetSurfacePageProvider.h"

#include "Core/CpuProfiler.h"
#include "Mathematics/CubeFaces.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/PageLoader.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "TerrainECS/TerrainSplatComposite.h"
#include "TerrainSurface/TerrainRuleRowWeights/SurfaceRuleBoxRowSet.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceRuleEval.h"
#include "TerrainSurface/TerrainSurfaceRuleRow.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <numbers>
#include <span>
#include <tuple>
#include <utility>

namespace GameEngine::TerrainECS
{
namespace
{

constexpr uint32 kWindowMargin = PageStreaming::kPageSurfaceWindowMarginSamples;
constexpr uint32 kWindowStride = PageStreaming::kPageOwnedSamples + 2u * kWindowMargin;
constexpr uint32 kSplatTexelBytes = 4u;
constexpr uint32 kNormalTexelBytes = 2u;

// `direction` made unit length in double. A float32 unit direction is off unit length by up to 2^-24:
// 3.6 cm at 600 km, a height error at one sample and a slope across two.
Mathematics::Vector3F64 UnitInDouble(const Mathematics::Vector3& direction)
{
    [[maybe_unused]] constexpr float64 kMaxUnitError = 1e-6;
    const Mathematics::Vector3F64 unit(direction);
    assert(std::abs(unit.LengthSquared() - 1.0) < kMaxUnitError && "a window direction is a unit vector");
    return unit.Normalize();
}

// The point `meters` from the origin along `unit`, a direction of unit length in double.
Mathematics::WorldPosition PointAlong(const Mathematics::Vector3F64& unit, float64 meters)
{
    const Mathematics::Vector3F64 point = unit * meters;
    return Mathematics::WorldPosition{point.X, point.Y, point.Z};
}

Mathematics::WorldPosition SurfacePoint(const PlanetSurfaceWindow& window, std::size_t index, float64 referenceRadius)
{
    return PointAlong(window.UnitDirections[index], referenceRadius + static_cast<float64>(window.Heights[index]));
}

// The surface's central-difference tangent at window sample `center` along `step` (1: a row, Stride: a
// column): (R + h) (d+ - d-) + (h+ - h-) d, the fragment's gradient terms, exactly negated when the two
// sides swap. The first term subtracts two unit points in double: a float has only centimeter steps at 600 km.
Mathematics::Vector3 CentralTangent(const PlanetSurfaceWindow& window, std::size_t center, std::size_t step,
                                    float64 referenceRadius)
{
    const float64 radius = referenceRadius + static_cast<float64>(window.Heights[center]);
    const float32 rise = window.Heights[center + step] - window.Heights[center - step];
    return (PointAlong(window.UnitDirections[center + step], radius) -
            PointAlong(window.UnitDirections[center - step], radius)) +
           window.Directions[center] * rise;
}

// `tangent` or its exact negation, whichever has its first nonzero component positive.
Mathematics::Vector3 CanonicalSign(const Mathematics::Vector3& tangent)
{
    const float32 lead = tangent.x != 0.0f ? tangent.x : (tangent.y != 0.0f ? tangent.y : tangent.z);
    return lead < 0.0f ? tangent * -1.0f : tangent;
}

// The rule inputs of one normal-plane row.
struct SplatRowScratch
{
    std::vector<float32> SlopeNormalized;
    std::vector<float32> SlopeDegrees;
    std::vector<float32> HeightMeters;
    std::vector<float32> LatitudeDegrees;
    // Empty when no row reads the noise.
    std::vector<Mathematics::WorldPosition> Positions;
};

// The buffers a fill reuses on its thread. Fills run at once on many workers, so each thread has its own.
struct FillScratch
{
    PlanetSurfaceWindow Window;
    std::vector<Mathematics::Vector3> WorldNormals;
    SplatRowScratch SplatRow;
    SurfaceRuleBoxRowSet RuleBoxes; // the border box of each rule that writes a splat channel
};

FillScratch& ThreadFillScratch()
{
    thread_local FillScratch scratch;
    return scratch;
}

// Composites each rule's row of box means (SurfaceRuleBoxRowSet::Row) on a row of splat texels, in rule
// order, then fills each texel's remainder. A rule with an empty row has no weight above 0 on it, and
// such a weight leaves a texel as it is, so its composite is skipped.
void CompositeSplatRow(std::span<const Components::TerrainSurfaceRule* const> rules, const SurfaceRuleBoxRowSet& boxes,
                       std::span<uint8> texels)
{
    std::array<std::span<const float32>, Components::kMaxTerrainSurfaceRules> means{};
    bool anyMeans = false;
    for (std::size_t rule = 0; rule < rules.size(); ++rule)
    {
        means[rule] = boxes.Row(rule);
        anyMeans = anyMeans || !means[rule].empty();
    }
    // The texels are all zero, and the remainder of an all-zero texel is none.
    if (!anyMeans)
        return;
    const std::size_t count = texels.size() / kSplatTexelBytes;
    for (std::size_t column = 0; column < count; ++column)
    {
        uint8* texel = &texels[column * kSplatTexelBytes];
        for (std::size_t rule = 0; rule < rules.size(); ++rule)
            if (!means[rule].empty())
                CompositeSplatTexel(texel, rules[rule]->MaterialSlot, means[rule][column], rules[rule]->Replace);
        FillSplatRemainder(texel);
    }
}

bool LexicographicLess(const Mathematics::Vector3& a, const Mathematics::Vector3& b)
{
    return std::tie(a.x, a.y, a.z) < std::tie(b.x, b.y, b.z);
}

// The unit vector of world axis `axis` times `sign`.
Mathematics::Vector3 AxisVector(uint8 axis, int8 sign)
{
    const float32 value = static_cast<float32>(sign);
    return Mathematics::Vector3(axis == 0 ? value : 0.0f, axis == 1 ? value : 0.0f, axis == 2 ? value : 0.0f);
}

} // namespace

Mathematics::Vector3 PlanetWindowNormal(const PlanetSurfaceWindow& window, uint32 column, uint32 row,
                                        float64 referenceRadius)
{
    assert(column >= 1u && row >= 1u && column + 1u < window.Stride && row + 1u < window.Stride);
    assert(window.UnitDirections.size() == window.Directions.size() && "the window comes from FillWindow");
    const std::size_t center = static_cast<std::size_t>(row) * window.Stride + column;
    Mathematics::Vector3 first = CanonicalSign(CentralTangent(window, center, 1u, referenceRadius));
    Mathematics::Vector3 second = CanonicalSign(CentralTangent(window, center, window.Stride, referenceRadius));
    // Across a face edge the two faces see a sample's tangents swapped or negated: the canonical sign
    // and order give the cross product the same operands, so the normal is bit-equal on both faces.
    if (LexicographicLess(second, first))
        std::swap(first, second);
    const Mathematics::Vector3& direction = window.Directions[center];
    const Mathematics::Vector3 normal = Mathematics::Vector3::Cross(first, second).NormalizeOr(direction);
    return Mathematics::Vector3::Dot(normal, direction) < 0.0f ? normal * -1.0f : normal;
}

PlanetSurfacePageProvider::PlanetSurfacePageProvider(
    std::shared_ptr<const PageStreaming::GeneratedHeightPageProvider> heights,
    std::span<const PageStreaming::HeightPageLayer* const> layers, const Components::TerrainSurfaceRulesEffect& rules,
    float64 referenceRadius)
    : m_Heights(std::move(heights))
    , m_Rules(rules)
    , m_ReferenceRadius(referenceRadius)
{
    m_Rules.RuleCount = std::min<uint32>(m_Rules.RuleCount, Components::kMaxTerrainSurfaceRules);
    for (const PageStreaming::HeightPageLayer* layer : layers)
        if (layer)
            m_Layers.push_back(*layer);
}

std::shared_ptr<const PageStreaming::GeneratedPagePlanes> PlanetSurfacePageProvider::MakePagePlanes(
    std::shared_ptr<const PlanetSurfacePageProvider> provider)
{
    auto planes = std::make_shared<PageStreaming::GeneratedPagePlanes>();
    const std::span<const PageStreaming::PageStoreLevel> levels = provider->m_Heights->Levels();
    planes->Levels.assign(levels.begin(), levels.end());
    planes->FaceCount = PageStreaming::kPageStoreMaxFaces;
    planes->Formats = {PageStreaming::PageFieldFormat::Rgba8, PageStreaming::PageFieldFormat::Bc5};
    planes->MarginSamples = kWindowMargin;
    planes->Fill = [provider = std::move(provider)](const PageStreaming::PageAddress& address,
                                                    std::span<const std::span<uint8>> filled) {
        return provider->FillPage(address, filled[0], filled[1]);
    };
    return planes;
}

bool PlanetSurfacePageProvider::FillWindow(const PageStreaming::PageAddress& address, PlanetSurfaceWindow& out) const
{
    out.Stride = kWindowStride;
    out.Heights.resize(static_cast<std::size_t>(kWindowStride) * kWindowStride);
    out.Directions.resize(out.Heights.size());
    if (!m_Heights || !m_Heights->FillPlanetWindow(address, kWindowMargin, out.Heights, out.Directions))
        return false;
    out.UnitDirections.resize(out.Directions.size());
    std::transform(out.Directions.begin(), out.Directions.end(), out.UnitDirections.begin(), UnitInDouble);
    for (const PageStreaming::HeightPageLayer& layer : m_Layers)
        layer.ApplyToWindow(address, kWindowMargin, out.Heights);
    return true;
}

bool PlanetSurfacePageProvider::FillPage(const PageStreaming::PageAddress& address, std::span<uint8> splat,
                                         std::span<uint8> normal) const
{
    GE_CPU_PROFILE_SCOPE("Terrain.PlanetSurfacePage");
    constexpr uint32 kSplatStride = PageStreaming::kPageStrideSamples;
    const uint32 normalStride = PageStreaming::PageStrideTexels(PageStreaming::PageFieldFormat::Bc5);
    if (splat.size() != static_cast<std::size_t>(kSplatStride) * kSplatStride * kSplatTexelBytes ||
        normal.size() != static_cast<std::size_t>(normalStride) * normalStride * kNormalTexelBytes)
        return false;
    FillScratch& scratch = ThreadFillScratch();
    PlanetSurfaceWindow& window = scratch.Window;
    if (!FillWindow(address, window))
        return false;

    // The face's tangent frame: x is the face's X axis made normal to the direction, z = x cross it.
    const Mathematics::CubeFaceAxes& axes = Mathematics::kCubeFaceAxes[address.Face];
    const Mathematics::Vector3 faceX = AxisVector(axes.XAxis, axes.XSign);
    const uint32 normalOffset = kWindowMargin - (normalStride - PageStreaming::kPageOwnedSamples) / 2u;
    // The world normal of each normal-plane texel; the splat texels are a subset and read them here.
    std::vector<Mathematics::Vector3>& worldNormals = scratch.WorldNormals;
    worldNormals.resize(static_cast<std::size_t>(normalStride) * normalStride);
    for (uint32 row = 0; row < normalStride; ++row)
        for (uint32 column = 0; column < normalStride; ++column)
        {
            const uint32 windowColumn = column + normalOffset;
            const uint32 windowRow = row + normalOffset;
            const Mathematics::Vector3 world = PlanetWindowNormal(window, windowColumn, windowRow, m_ReferenceRadius);
            worldNormals[static_cast<std::size_t>(row) * normalStride + column] = world;
            const Mathematics::Vector3& direction =
                window.Directions[static_cast<std::size_t>(windowRow) * kWindowStride + windowColumn];
            const Mathematics::Vector3 tangentX =
                (faceX - direction * Mathematics::Vector3::Dot(faceX, direction)).Normalize();
            const Mathematics::Vector3 tangentZ = Mathematics::Vector3::Cross(tangentX, direction);
            const Mathematics::Vector3 local(Mathematics::Vector3::Dot(world, tangentX),
                                             Mathematics::Vector3::Dot(world, direction),
                                             Mathematics::Vector3::Dot(world, tangentZ));
            PageStreaming::EncodeNormalSample(
                local, &normal[(static_cast<std::size_t>(row) * normalStride + column) * kNormalTexelBytes]);
        }

    const uint32 splatOffset = kWindowMargin - PageStreaming::kPageApronSamples;
    static_assert(PageStreaming::kPageApronSamples <= PageStreaming::kPageBlockTexels,
                  "the splat texels lie inside the normal plane's texels");
    // The normal plane reaches this many texels past the splat's, and a splat texel's border box
    // stays inside it. So at a level with samples 1/4 m apart or closer, a planet's border is narrower
    // than on a planar terrain of the same spacing.
    constexpr uint32 kBoxReach = PageStreaming::kPageBlockTexels - PageStreaming::kPageApronSamples;

    // The rules that write a splat channel, in rule order.
    const std::span<const Components::TerrainSurfaceRule> rules(m_Rules.Rules, m_Rules.RuleCount);
    std::array<const Components::TerrainSurfaceRule*, Components::kMaxTerrainSurfaceRules> splatRules{};
    std::size_t splatRuleCount = 0;
    for (const Components::TerrainSurfaceRule& rule : rules)
        if (rule.MaterialSlot < kSplatTexelBytes)
            splatRules[splatRuleCount++] = &rule;
    std::fill(splat.begin(), splat.end(), uint8{0});
    if (splatRuleCount == 0u)
        return true;

    // Each rule's border box mean at the splat texels, made a row at a time. The rules measure the
    // normal-plane texels that the boxes cover: the splat texels and `radius` texels around them.
    const uint32 radius = std::min(SurfaceRuleBorderRadius(PlanetLevelSpacingMeters(address.Level)), kBoxReach);
    const uint32 measureFirst = splatOffset - normalOffset - radius;
    const uint32 measureStride = kSplatStride + 2u * radius;
    SurfaceRuleBoxRowSet& boxes = scratch.RuleBoxes;
    boxes.Begin(splatRuleCount, measureStride, measureStride, radius, radius, radius, radius + kSplatStride - 1u, radius,
                radius + kSplatStride - 1u);
    const TerrainRuleMeasurements measured = TerrainRuleMeasurementsOf(rules);
    SplatRowScratch& rowScratch = scratch.SplatRow;
    for (std::vector<float32>* measurement : {&rowScratch.SlopeNormalized, &rowScratch.SlopeDegrees,
                                              &rowScratch.HeightMeters, &rowScratch.LatitudeDegrees})
        measurement->resize(measureStride);
    rowScratch.Positions.resize(measured.Noise ? measureStride : 0u);
    const TerrainRuleSampleRow samples{rowScratch.SlopeNormalized, rowScratch.SlopeDegrees, rowScratch.HeightMeters,
                                       rowScratch.LatitudeDegrees};
    const std::span<const Components::TerrainSurfaceRule* const> splatRuleRows(splatRules.data(), splatRuleCount);
    for (uint32 row = measureFirst; row < measureFirst + measureStride; ++row)
    {
        for (uint32 sample = 0; sample < measureStride; ++sample)
        {
            const uint32 column = measureFirst + sample;
            const std::size_t index =
                static_cast<std::size_t>(row + normalOffset) * kWindowStride + (column + normalOffset);
            const Mathematics::WorldPosition position = SurfacePoint(window, index, m_ReferenceRadius);
            const TerrainRuleSample ruleSample = MakePlanetRuleSample(
                position, worldNormals[static_cast<std::size_t>(row) * normalStride + column], m_ReferenceRadius,
                measured);
            rowScratch.SlopeNormalized[sample] = ruleSample.SlopeNormalized;
            rowScratch.SlopeDegrees[sample] = ruleSample.SlopeDegrees;
            rowScratch.HeightMeters[sample] = ruleSample.HeightMeters;
            rowScratch.LatitudeDegrees[sample] = ruleSample.LatitudeDegrees;
            if (measured.Noise)
                rowScratch.Positions[sample] = position;
        }
        for (std::size_t rule = 0; rule < splatRuleCount; ++rule)
            EvaluatePlanetSurfaceRuleWeightRow(*splatRules[rule], samples, rowScratch.Positions,
                                               boxes.WeightsToAdd(rule));
        boxes.AddRow();
        while (boxes.RowReady())
        {
            const std::size_t splatRow = boxes.ReadyRow() - radius;
            boxes.TakeRow();
            CompositeSplatRow(splatRuleRows, boxes,
                              splat.subspan(splatRow * kSplatStride * kSplatTexelBytes, kSplatStride * kSplatTexelBytes));
        }
    }
    return true;
}

float32 PlanetSurfacePageProvider::PlanetLevelSpacingMeters(uint32 level) const
{
    // A face spans a quarter of a great circle on the equal-angle lattice, so its samples are evenly
    // spaced in angle: every page of a level has the same spacing, and so the same border box.
    const std::span<const PageStreaming::PageStoreLevel> levels = m_Heights->Levels();
    if (level >= levels.size() || levels[level].SamplesX < 2u)
        return 0.0f;
    const float64 quarterArc = 0.5 * std::numbers::pi * m_ReferenceRadius;
    return static_cast<float32>(quarterArc / static_cast<float64>(levels[level].SamplesX - 1u));
}

} // namespace GameEngine::TerrainECS
