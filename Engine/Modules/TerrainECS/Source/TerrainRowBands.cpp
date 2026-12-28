#include "TerrainRowBands.h"

#include "JobSystem/WorkStealingThreadPool.h"
#include "ModifierStack/TerrainModifierFootprint.h"
#include "TerrainECS/TerrainGpuBake.h"
#include "TerrainECS/TerrainService.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <vector>

namespace GameEngine::TerrainECS
{

BakeBandRegion UnionOf(const BakeBandRegion& a, const BakeBandRegion& b)
{
    return BakeBandRegion{std::min(a.MinX, b.MinX), std::min(a.MinZ, b.MinZ), std::max(a.MaxX, b.MaxX),
                          std::max(a.MaxZ, b.MaxZ)};
}

int32 AxisSample(float32 value, float32 origin, float32 size, uint32 samples, bool roundUp)
{
    const float32 sample = Math::Clamp01((value - origin) / size) * (samples - 1);
    return static_cast<int32>(roundUp ? std::ceil(sample) : std::floor(sample));
}

std::vector<float32> OwnerTilePositions(uint32 first, uint32 last, uint32 level, uint32 tileSamples, uint32 tiles,
                                        float32 terrainOrigin, float32 tileWorldSize)
{
    const uint64 interior = tileSamples - 1u;
    const float32 spacing = tileWorldSize / static_cast<float32>(interior);
    std::vector<float32> positions;
    positions.reserve(last - first + 1u);
    for (uint32 sample = first; sample <= last; ++sample)
    {
        const uint64 level0 = static_cast<uint64>(sample) << level;
        const uint64 tile = std::min<uint64>(level0 / interior, tiles - 1u);
        const float32 tileOrigin = TileWorldOrigin(terrainOrigin, static_cast<int32>(tile), tileWorldSize);
        positions.push_back(tileOrigin + static_cast<float32>(level0 - tile * interior) * spacing);
    }
    return positions;
}

Mathematics::WorldPosition ExactTileCorner(const Mathematics::WorldPosition& exactCorner, float32 tileSize,
                                           TileCoord coord)
{
    return Mathematics::WorldPosition{ExactGridPosition(exactCorner.X, tileSize, coord.X), 0.0,
                                      ExactGridPosition(exactCorner.Z, tileSize, coord.Z)};
}

GpuSectorSplit SplitForGpuBake(const Mathematics::WorldPosition& exact)
{
    Mathematics::Vector3Int sector;
    Mathematics::Vector3 local;
    exact.ToSector(sector, local);
    return GpuSectorSplit{sector.x, sector.z, local.x, local.z};
}

void SetGpuBakeTileSplits(TerrainHeightBakePush& push, const GpuSectorSplit& first, const GpuSectorSplit& end)
{
    constexpr int32 kStepLimit = 1 << kExactEndSectorStepBits;
    const int32 stepsX = end.SectorX - first.SectorX;
    const int32 stepsZ = end.SectorZ - first.SectorZ;
    assert(stepsX >= 0 && stepsX < kStepLimit && stepsZ >= 0 && stepsZ < kStepLimit &&
           "the next tile's first sample must lie less than 2^16 sectors past this tile's on each axis");
    push.ExactOrigin = first;
    push.ExactEndSectorSteps = static_cast<uint32>(stepsX) | (static_cast<uint32>(stepsZ) << kExactEndSectorStepBits);
    push.ExactEndLocalX = end.LocalX;
    push.ExactEndLocalZ = end.LocalZ;
}

std::vector<float64> OwnerTileExactPositions(uint32 first, uint32 last, uint32 level, uint32 tileSamples, uint32 tiles,
                                             float64 exactCorner, float32 tileWorldSize)
{
    const uint64 interior = tileSamples - 1u;
    const float32 spacing = tileWorldSize / static_cast<float32>(interior);
    std::vector<float64> positions;
    positions.reserve(last - first + 1u);
    for (uint32 sample = first; sample <= last; ++sample)
    {
        const uint64 level0 = static_cast<uint64>(sample) << level;
        const uint64 tile = std::min<uint64>(level0 / interior, tiles - 1u);
        positions.push_back(ExactGridPosition(ExactGridPosition(exactCorner, tileWorldSize, static_cast<int64>(tile)),
                                              spacing, static_cast<int64>(level0 - tile * interior)));
    }
    return positions;
}

std::vector<float64> ExactGridPositions(float64 exactOrigin, float32 spacing, uint32 count)
{
    std::vector<float64> positions(count);
    for (uint32 i = 0; i < count; ++i)
        positions[i] = ExactGridPosition(exactOrigin, spacing, i);
    return positions;
}

void FillExactGridAxes(float32 originX, float32 originZ, float32 sizeX, float32 sizeZ,
                       const Mathematics::WorldPosition& exactOrigin, uint32 width, uint32 height,
                       std::vector<float64>& outX, std::vector<float64>& outZ)
{
    outX.clear();
    outZ.clear();
    if (width < 2u || height < 2u || LatticeInNearBand(originX, originZ, sizeX, sizeZ))
        return;
    outX = ExactGridPositions(exactOrigin.X, sizeX / static_cast<float32>(width - 1u), width);
    outZ = ExactGridPositions(exactOrigin.Z, sizeZ / static_cast<float32>(height - 1u), height);
}

namespace
{

// The samples of one rect in one cell of the grid.
struct CellPart
{
    int32 CellZ = 0;
    int32 CellX = 0;
    BakeBandRegion Samples;
};

std::vector<CellPart> PartsByCell(const std::vector<BakeBandRegion>& rects, int32 cellSamples)
{
    std::vector<CellPart> parts;
    for (const BakeBandRegion& rect : rects)
        for (int32 cellZ = rect.MinZ / cellSamples; cellZ <= rect.MaxZ / cellSamples; ++cellZ)
            for (int32 cellX = rect.MinX / cellSamples; cellX <= rect.MaxX / cellSamples; ++cellX)
            {
                const int32 firstX = cellX * cellSamples;
                const int32 firstZ = cellZ * cellSamples;
                parts.push_back(CellPart{cellZ, cellX,
                                         BakeBandRegion{std::max(rect.MinX, firstX), std::max(rect.MinZ, firstZ),
                                                        std::min(rect.MaxX, firstX + cellSamples - 1),
                                                        std::min(rect.MaxZ, firstZ + cellSamples - 1)}});
            }
    std::sort(parts.begin(), parts.end(), [](const CellPart& a, const CellPart& b) {
        return a.CellZ != b.CellZ ? a.CellZ < b.CellZ : a.CellX < b.CellX;
    });
    return parts;
}

} // namespace

void MakeDisjointRects(std::vector<BakeBandRegion>& rects, int32 cellSamples)
{
    assert(cellSamples > 0);
    if (rects.size() < 2)
        return;
    const std::vector<CellPart> parts = PartsByCell(rects, cellSamples);
    rects.clear();
    // The rects that end in the cell row above, which a run of the same columns can go on from.
    std::size_t aboveFirst = 0;
    std::size_t aboveLast = 0;
    for (std::size_t first = 0; first < parts.size();)
    {
        const std::size_t rowFirst = rects.size();
        const int32 cellZ = parts[first].CellZ;
        while (first < parts.size() && parts[first].CellZ == cellZ)
        {
            // A run's bounds stay inside its cells, so two runs share no sample.
            BakeBandRegion run = parts[first].Samples;
            std::size_t next = first + 1u;
            for (; next < parts.size() && parts[next].CellZ == cellZ && parts[next].CellX <= parts[next - 1u].CellX + 1;
                 ++next)
                run = UnionOf(run, parts[next].Samples);
            first = next;
            for (std::size_t above = aboveFirst; above < aboveLast; ++above)
                if (rects[above].MinX == run.MinX && rects[above].MaxX == run.MaxX && rects[above].MaxZ + 1 == run.MinZ)
                {
                    run.MinZ = rects[above].MinZ;
                    rects[above].MaxZ = rects[above].MinZ - 1; // empty: it goes on in `run`
                    break;
                }
            rects.push_back(run);
        }
        aboveFirst = rowFirst;
        aboveLast = rects.size();
    }
    std::erase_if(rects, [](const BakeBandRegion& rect) { return rect.MaxZ < rect.MinZ; });
}

int32 SplatBandRows(uint32 boxRadius)
{
    // SurfaceRuleBorderRadius bounds the radius at 2^24, so 8r stays an int32.
    return std::max(kBakeBandRows, kSplatBandRowsPerBoxRadius * static_cast<int32>(boxRadius));
}

uint32 RunRowBands(JobSystem::WorkStealingThreadPool* pool, std::span<const BakeBandRegion> regions, int32 bandRows,
                   ShortLastBand shortLastBand,
                   const std::function<void(std::size_t, int32, int32, int32, int32)>& rowFn,
                   const std::atomic<bool>* cancel)
{
    assert(bandRows > 0);
    uint64 totalTexels = 0;
    for (const BakeBandRegion& r : regions)
        totalTexels += static_cast<uint64>(r.MaxX - r.MinX + 1) * static_cast<uint64>(r.MaxZ - r.MinZ + 1);
    const bool onThisThread = pool == nullptr || totalTexels < kParallelBakeMinTexels;
    if (onThisThread && cancel == nullptr)
    {
        for (std::size_t i = 0; i < regions.size(); ++i)
            rowFn(i, regions[i].MinX, regions[i].MaxX, regions[i].MinZ, regions[i].MaxZ);
        return 0;
    }
    struct Band { std::size_t Region; int32 MinX, MaxX, Z0, Z1; };
    std::vector<Band> bands;
    for (std::size_t i = 0; i < regions.size(); ++i)
    {
        const BakeBandRegion& region = regions[i];
        for (int32 z0 = region.MinZ; z0 <= region.MaxZ;)
        {
            int32 z1 = std::min(z0 + bandRows - 1, region.MaxZ);
            if (shortLastBand == ShortLastBand::JoinsPrevious && region.MaxZ - z1 < bandRows)
                z1 = region.MaxZ;
            bands.push_back(Band{i, region.MinX, region.MaxX, z0, z1});
            z0 = z1 + 1;
        }
    }
    if (onThisThread)
    {
        for (const Band& band : bands)
        {
            if (cancel->load(std::memory_order_relaxed))
                break;
            rowFn(band.Region, band.MinX, band.MaxX, band.Z0, band.Z1);
        }
        return 0;
    }
    // One ParallelFor unit per row band keeps the pool busy when there are few regions. The wave scheduler
    // runs a bake on a pool worker, so the fork must be legal on a worker, which ParallelFor is.
    JobSystem::ParallelFor(pool, bands.size(), [&rowFn, &bands, cancel](std::size_t i) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed))
            return;
        const Band& band = bands[i];
        rowFn(band.Region, band.MinX, band.MaxX, band.Z0, band.Z1);
    });
    return static_cast<uint32>(bands.size());
}

} // namespace GameEngine::TerrainECS
