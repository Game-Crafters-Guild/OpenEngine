// The surface page bake: the splat, normal, grass control and color of a surface page of any level,
// made by the same passes as the tile bake (design page-streaming 3.8, the baked-page cache).

#include "ModifierStack/TerrainModifierFootprint.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainRowBands.h"
#include "TerrainSurface/TerrainRuleRowWeights/TerrainRuleRowWeights.h"

#include "TerrainECS/TerrainSurface/TerrainSurfaceBakeInputs.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceRuleEval.h"

#include "TerrainECS/TerrainColorMap/TerrainColorMap.h"
#include "TerrainECS/TerrainGrass/TerrainGrassField.h"
#include "TerrainECS/TerrainZonePayload.h"

#include "PageStreaming/PageAddress.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"

#include "Mathematics/Vector3.h"

#include <algorithm>
#include <cassert>

namespace GameEngine::TerrainECS
{

namespace
{

// The first level-0 sample of a page's stride of `format` along one axis: its first owned sample
// less the format's apron.
int64 PageFirstSample(uint32 page, PageStreaming::PageFieldFormat format)
{
    const int64 apron = (PageStreaming::PageStrideTexels(format) - PageStreaming::kPageOwnedSamples) / 2u;
    return static_cast<int64>(page) * PageStreaming::kPageOwnedSamples - apron;
}

uint32 ClampSample(int64 sample, uint32 samples)
{
    return static_cast<uint32>(std::clamp<int64>(sample, 0, static_cast<int64>(samples) - 1));
}

// The terrain samples under a page's stride, at least two a side, and their world positions. The exact positions
// (OwnerTileExactPositions, as the splat page's) are empty when the lattice is inside the near band (LatticeInNearBand
// of its first sample and its extent).
struct PageLattice
{
    int64 FirstX = 0;
    int64 FirstZ = 0;
    uint32 X0 = 0;
    uint32 Z0 = 0;
    uint32 Width = 0;
    uint32 Height = 0;
    std::vector<float32> WorldX;
    std::vector<float32> WorldZ;
    std::vector<float64> ExactX;
    std::vector<float64> ExactZ;

    float32 SizeX() const { return WorldX.back() - WorldX.front(); }
    float32 SizeZ() const { return WorldZ.back() - WorldZ.front(); }
};

bool MakePageLattice(const TerrainSurfaceBakeInputs& inputs, const PageStreaming::PageAddress& address,
                     const PageStreaming::PageStoreLevel& level, PageStreaming::PageFieldFormat format,
                     PageLattice& lattice)
{
    const uint32 tileW = inputs.Config.TileConfig.HeightmapWidth;
    const uint32 tileH = inputs.Config.TileConfig.HeightmapHeight;
    if (tileW < 2u || tileH < 2u || address.X >= level.PagesX || address.Z >= level.PagesZ || level.SamplesX < 2u ||
        level.SamplesZ < 2u)
        return false;
    const uint32 stride = PageStreaming::PageStrideTexels(format);
    lattice.FirstX = PageFirstSample(address.X, format);
    lattice.FirstZ = PageFirstSample(address.Z, format);
    lattice.X0 = std::min(ClampSample(lattice.FirstX, level.SamplesX), level.SamplesX - 2u);
    lattice.Z0 = std::min(ClampSample(lattice.FirstZ, level.SamplesZ), level.SamplesZ - 2u);
    const uint32 x1 = std::max(ClampSample(lattice.FirstX + stride - 1, level.SamplesX), lattice.X0 + 1u);
    const uint32 z1 = std::max(ClampSample(lattice.FirstZ + stride - 1, level.SamplesZ), lattice.Z0 + 1u);
    lattice.Width = x1 - lattice.X0 + 1u;
    lattice.Height = z1 - lattice.Z0 + 1u;
    lattice.WorldX = OwnerTilePositions(lattice.X0, x1, address.Level, tileW, inputs.Config.TilesPerAxisX,
                                        inputs.WorldOriginX, inputs.Config.TileWorldSize);
    lattice.WorldZ = OwnerTilePositions(lattice.Z0, z1, address.Level, tileH, inputs.Config.TilesPerAxisZ,
                                        inputs.WorldOriginZ, inputs.Config.TileWorldSize);
    lattice.ExactX.clear();
    lattice.ExactZ.clear();
    if (!LatticeInNearBand(lattice.WorldX.front(), lattice.WorldZ.front(), lattice.SizeX(), lattice.SizeZ()))
    {
        lattice.ExactX = OwnerTileExactPositions(lattice.X0, x1, address.Level, tileW, inputs.Config.TilesPerAxisX,
                                                 inputs.ExactCorner.X, inputs.Config.TileWorldSize);
        lattice.ExactZ = OwnerTileExactPositions(lattice.Z0, z1, address.Level, tileH, inputs.Config.TilesPerAxisZ,
                                                 inputs.ExactCorner.Z, inputs.Config.TileWorldSize);
    }
    return true;
}

// Composes the grass control field on `lattice` under `modifiers`, its ground darkening included.
void ComposeLatticeGrassField(const PageLattice& lattice, std::span<const ResolvedModifier> modifiers,
                              TerrainGrassField& field)
{
    ComposeTerrainGrassField(field, lattice.Width, lattice.Height, lattice.SizeX(), lattice.SizeZ(),
                             lattice.WorldX.front(), lattice.WorldZ.front(), lattice.ExactX, lattice.ExactZ,
                             modifiers);
}

// Copies `texels` (the lattice's samples, `channels` bytes each) to the page's stride. A stride
// sample outside the terrain takes the nearest sample inside it, as the store's clamped edges do.
void CopyLatticeToStride(const PageLattice& lattice, const PageStreaming::PageStoreLevel& level, uint32 stride,
                         uint32 channels, std::span<const uint8> texels, std::vector<uint8>& outTexels)
{
    outTexels.resize(static_cast<std::size_t>(stride) * stride * channels);
    for (uint32 j = 0; j < stride; ++j)
    {
        const uint32 gz = ClampSample(lattice.FirstZ + j, level.SamplesZ);
        for (uint32 i = 0; i < stride; ++i)
        {
            const uint32 gx = ClampSample(lattice.FirstX + i, level.SamplesX);
            const std::size_t from =
                (static_cast<std::size_t>(gz - lattice.Z0) * lattice.Width + (gx - lattice.X0)) * channels;
            std::copy_n(&texels[from], channels, &outTexels[(static_cast<std::size_t>(j) * stride + i) * channels]);
        }
    }
}

} // namespace

uint32 SurfaceHeightReach(PageStreaming::PageFieldFormat format, float32 spacingMeters)
{
    const bool readsSplat = format == PageStreaming::PageFieldFormat::Rgba8 ||
                            format == PageStreaming::PageFieldFormat::Rgba8Srgb;
    return readsSplat ? 1u + SurfaceRuleBorderRadius(spacingMeters) : 1u;
}

float32 SurfacePageSpacingMeters(const TiledTerrainConfig& config, uint32 level)
{
    const uint32 samples = std::max(config.TileConfig.HeightmapWidth, config.TileConfig.HeightmapHeight);
    if (samples < 2u)
        return 0.0f;
    return static_cast<float32>(1u << level) * config.TileWorldSize / static_cast<float32>(samples - 1u);
}

PageStreaming::PageSampleRect SurfaceHeightRect(const PageStreaming::PageStoreLevel& level, uint32 pageX, uint32 pageZ,
                                                PageStreaming::PageFieldFormat format, float32 spacingMeters)
{
    const int64 reach = static_cast<int64>(SurfaceHeightReach(format, spacingMeters));
    const int64 firstX = PageFirstSample(pageX, format) - reach;
    const int64 firstZ = PageFirstSample(pageZ, format) - reach;
    const int64 last = static_cast<int64>(PageStreaming::PageStrideTexels(format)) - 1 + 2 * reach;
    return PageStreaming::PageSampleRect{ClampSample(firstX, level.SamplesX), ClampSample(firstZ, level.SamplesZ),
                                         ClampSample(firstX + last, level.SamplesX),
                                         ClampSample(firstZ + last, level.SamplesZ)};
}

bool BakeSurfaceNormalPage(const TiledTerrainConfig& config, float32 heightScale,
                           const PageStreaming::PageAddress& address, const PageStreaming::PageStoreLevel& level,
                           const SurfaceHeightWindow& heights, std::vector<uint8>& outTexels)
{
    constexpr PageStreaming::PageFieldFormat kFormat = PageStreaming::PageFieldFormat::Bc5;
    const uint32 tileW = config.TileConfig.HeightmapWidth;
    const uint32 tileH = config.TileConfig.HeightmapHeight;
    if (tileW < 2u || tileH < 2u || address.X >= level.PagesX || address.Z >= level.PagesZ)
        return false;
    const PageStreaming::PageSampleRect rect =
        SurfaceHeightRect(level, address.X, address.Z, kFormat, SurfacePageSpacingMeters(config, address.Level));
    if (heights.Rect.MinX != rect.MinX || heights.Rect.MinZ != rect.MinZ || heights.Rect.MaxX != rect.MaxX ||
        heights.Rect.MaxZ != rect.MaxZ ||
        heights.Heights.size() != static_cast<std::size_t>(rect.Width()) * rect.Height())
        return false;

    Terrain::HeightfieldData field;
    field.Resize(rect.Width(), rect.Height());
    for (uint32 z = 0; z < rect.Height(); ++z)
        for (uint32 x = 0; x < rect.Width(); ++x)
            field.SetSample(x, z, heights.Heights[static_cast<std::size_t>(z) * rect.Width() + x]);

    // GenerateNormalmapFromHeightfield's spacing in normalized height units, times the level's step.
    const float32 normalHeightScale = std::max(heightScale, 0.001f);
    const float32 levelScale = static_cast<float32>(1u << address.Level);
    const float32 spacingX =
        config.TileWorldSize / (static_cast<float32>(tileW - 1u) * normalHeightScale) * levelScale;
    const float32 spacingZ =
        config.TileWorldSize / (static_cast<float32>(tileH - 1u) * normalHeightScale) * levelScale;

    // A stride sample outside the terrain takes the nearest sample inside it, as the store's
    // clamped edges do. At the terrain's edge the difference is one-sided, as a tile with no neighbor takes it.
    const uint32 stride = PageStreaming::PageStrideTexels(kFormat);
    outTexels.assign(static_cast<std::size_t>(stride) * stride * PageStreaming::PageTexelBytes(kFormat), 0u);
    for (uint32 j = 0; j < stride; ++j)
    {
        const uint32 gz = ClampSample(PageFirstSample(address.Z, kFormat) + j, level.SamplesZ);
        for (uint32 i = 0; i < stride; ++i)
        {
            const uint32 gx = ClampSample(PageFirstSample(address.X, kFormat) + i, level.SamplesX);
            assert(rect.Contains(gx, gz));
            const Mathematics::Vector3 normal = field.ComputeNormalWithNeighbor(
                static_cast<int32>(gx - rect.MinX), static_cast<int32>(gz - rect.MinZ), spacingX, spacingZ, nullptr,
                nullptr, nullptr, nullptr);
            PageStreaming::EncodeNormalSample(normal, &outTexels[(static_cast<std::size_t>(j) * stride + i) * 2u]);
        }
    }
    return true;
}

bool TerrainModifierSystem::BakeSurfaceSplatPage(const TerrainSurfaceBakeInputs& inputs,
                                                 const PageStreaming::PageAddress& address,
                                                 const PageStreaming::PageStoreLevel& level,
                                                 const SurfaceHeightWindow& heights, std::vector<uint8>& outTexels)
{
    const TiledTerrainConfig& config = inputs.Config;
    const uint32 pageX = address.X;
    const uint32 pageZ = address.Z;
    const uint32 tileW = config.TileConfig.HeightmapWidth;
    const uint32 tileH = config.TileConfig.HeightmapHeight;
    if (tileW < 2u || tileH < 2u || config.TilesPerAxisX == 0u || config.TilesPerAxisZ == 0u ||
        pageX >= level.PagesX || pageZ >= level.PagesZ)
        return false;
    constexpr PageStreaming::PageFieldFormat kFormat = PageStreaming::PageFieldFormat::Rgba8;
    const PageStreaming::PageSampleRect rect =
        SurfaceHeightRect(level, pageX, pageZ, kFormat, SurfacePageSpacingMeters(config, address.Level));
    if (heights.Rect.MinX != rect.MinX || heights.Rect.MinZ != rect.MinZ || heights.Rect.MaxX != rect.MaxX ||
        heights.Rect.MaxZ != rect.MaxZ ||
        heights.Heights.size() != static_cast<std::size_t>(rect.Width()) * rect.Height())
        return false;

    Terrain::HeightfieldData field;
    field.Resize(rect.Width(), rect.Height());
    for (uint32 z = 0; z < rect.Height(); ++z)
        for (uint32 x = 0; x < rect.Width(); ++x)
            field.SetSample(x, z, heights.Heights[static_cast<std::size_t>(z) * rect.Width() + x]);

    SplatTexelLattice lattice;
    const float32 levelScale = static_cast<float32>(1u << address.Level);
    lattice.SpacingX = levelScale * config.TileWorldSize / static_cast<float32>(tileW - 1u);
    lattice.SpacingZ = levelScale * config.TileWorldSize / static_cast<float32>(tileH - 1u);
    lattice.WorldX = OwnerTilePositions(rect.MinX, rect.MaxX, address.Level, tileW, config.TilesPerAxisX,
                                        inputs.WorldOriginX, config.TileWorldSize);
    lattice.WorldZ = OwnerTilePositions(rect.MinZ, rect.MaxZ, address.Level, tileH, config.TilesPerAxisZ,
                                        inputs.WorldOriginZ, config.TileWorldSize);
    lattice.ExactX = OwnerTileExactPositions(rect.MinX, rect.MaxX, address.Level, tileW, config.TilesPerAxisX,
                                             inputs.ExactCorner.X, config.TileWorldSize);
    lattice.ExactZ = OwnerTileExactPositions(rect.MinZ, rect.MaxZ, address.Level, tileH, config.TilesPerAxisZ,
                                             inputs.ExactCorner.Z, config.TileWorldSize);

    // Zero is the unbaked base, as ResetSplatmap makes it.
    std::vector<uint8> splat(static_cast<std::size_t>(rect.Width()) * rect.Height() * 4u, 0u);
    RuleRowWeights rowWeights;
    ApplySplatModifiers(splat, rect.Width(), rect.Height(), SurfaceRuleHeights{&field, &lattice, 0, 0}, lattice,
                        inputs.SurfaceHeightScale, inputs.Stack->AppliedModifiers, 0, 0, kRegionUnbounded,
                        kRegionUnbounded, rowWeights, inputs.LayerClampWarnings, inputs.UnaddressableRulesWarnings);

    // Cut the page's stride from the window. A stride sample outside the terrain takes the
    // nearest sample inside it, as the store's clamped edges do.
    constexpr uint32 kStride = PageStreaming::kPageStrideSamples;
    const uint32 samplesX = level.SamplesX;
    const uint32 samplesZ = level.SamplesZ;
    outTexels.assign(static_cast<std::size_t>(PageStreaming::kPageSampleCount) * 4u, 0u);
    for (uint32 j = 0; j < kStride; ++j)
    {
        const uint32 gz = ClampSample(PageFirstSample(pageZ, kFormat) + j, samplesZ);
        for (uint32 i = 0; i < kStride; ++i)
        {
            const uint32 gx = ClampSample(PageFirstSample(pageX, kFormat) + i, samplesX);
            assert(rect.Contains(gx, gz));
            const std::size_t from = (static_cast<std::size_t>(gz - rect.MinZ) * rect.Width() + (gx - rect.MinX)) * 4u;
            std::copy_n(&splat[from], 4u, &outTexels[(static_cast<std::size_t>(j) * kStride + i) * 4u]);
        }
    }
    return true;
}

bool TerrainModifierSystem::BakeSurfaceGrassPage(const TerrainSurfaceBakeInputs& inputs,
                                                 const PageStreaming::PageAddress& address,
                                                 const PageStreaming::PageStoreLevel& level,
                                                 std::vector<uint8>& outTexels)
{
    constexpr PageStreaming::PageFieldFormat kFormat = PageStreaming::PageFieldFormat::Rg8;
    PageLattice lattice;
    if (!MakePageLattice(inputs, address, level, kFormat, lattice))
        return false;
    TerrainGrassField field;
    ComposeLatticeGrassField(lattice, inputs.Stack->GrassModifiers, field);
    const uint32 stride = PageStreaming::PageStrideTexels(kFormat);
    // A field with no pixels is neutral.
    if (field.Pixels.empty())
    {
        outTexels.assign(static_cast<std::size_t>(stride) * stride * kTerrainGrassFieldChannels, 255u);
        return true;
    }
    CopyLatticeToStride(lattice, level, stride, kTerrainGrassFieldChannels, field.Pixels, outTexels);
    return true;
}

bool TerrainModifierSystem::BakeSurfaceColorPage(const TerrainSurfaceBakeInputs& inputs,
                                                 const PageStreaming::PageAddress& address,
                                                 const PageStreaming::PageStoreLevel& level,
                                                 std::span<const uint8> splatTexels,
                                                 std::vector<uint8>& outTexels)
{
    constexpr PageStreaming::PageFieldFormat kFormat = PageStreaming::PageFieldFormat::Rgba8Srgb;
    const uint32 stride = PageStreaming::PageStrideTexels(kFormat);
    PageLattice lattice;
    if (splatTexels.size() != static_cast<std::size_t>(stride) * stride * 4u ||
        !MakePageLattice(inputs, address, level, kFormat, lattice))
        return false;
    // The splat under the lattice. The splat page holds the stride from (FirstX, FirstZ).
    std::vector<uint8> splat(static_cast<std::size_t>(lattice.Width) * lattice.Height * 4u);
    for (uint32 z = 0; z < lattice.Height; ++z)
    {
        const std::size_t row = static_cast<std::size_t>(lattice.Z0 + z - lattice.FirstZ) * stride;
        const std::size_t from = (row + static_cast<std::size_t>(lattice.X0 - lattice.FirstX)) * 4u;
        std::copy_n(&splatTexels[from], static_cast<std::size_t>(lattice.Width) * 4u,
                    &splat[static_cast<std::size_t>(z) * lattice.Width * 4u]);
    }
    TerrainGrassField grass;
    ComposeLatticeGrassField(lattice, inputs.Stack->GrassModifiers, grass);
    TerrainColorComposeInputs compose;
    compose.Width = lattice.Width;
    compose.Height = lattice.Height;
    compose.OriginX = lattice.WorldX.front();
    compose.OriginZ = lattice.WorldZ.front();
    compose.SizeX = lattice.SizeX();
    compose.SizeZ = lattice.SizeZ();
    compose.ExactX = lattice.ExactX;
    compose.ExactZ = lattice.ExactZ;
    compose.Splat = {splat.data(), lattice.Width, lattice.Height, true};
    compose.Grass = {&grass, compose.OriginX, compose.OriginZ, compose.SizeX, compose.SizeZ};
    compose.Write = inputs.GroundWrite;
    compose.Zones = inputs.Stack->ColorZones;
    TerrainColorMap map;
    ComposeTerrainColorMap(map, compose);
    // A map that no writer reaches holds no pixels: every texel is unwritten (0, 0, 0, 0).
    if (map.Pixels.empty())
    {
        outTexels.assign(static_cast<std::size_t>(stride) * stride * kTerrainColorMapChannels, 0u);
        return true;
    }
    CopyLatticeToStride(lattice, level, stride, kTerrainColorMapChannels, map.Pixels, outTexels);
    return true;
}

std::shared_ptr<const TerrainSurfaceBakeInputs> TerrainModifierSystem::SnapshotSurfaceBake(
    const TiledTerrainData& tiled, float32 heightScale, const TerrainColorGroundWrite& write) const
{
    auto inputs = std::make_shared<TerrainSurfaceBakeInputs>();
    // The page fill reads SurfaceHeightScale and no world Y, so the base inputs' scale stays not set and their Y
    // stays 0, and ComposeTile refuses such inputs.
    FillModifierBakeInputs(tiled.GetPlacement(), kHeightScaleNotSet, /*terrainOriginY*/ 0.0f, StackInFrameOf(tiled),
                           *inputs);
    inputs->SurfaceHeightScale = heightScale;
    inputs->GroundWrite = write;
    return inputs;
}

} // namespace GameEngine::TerrainECS
