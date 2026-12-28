#pragma once

#include "TerrainECS/BakeBandRegion.h"
#include "Types/Types.h"

#include <atomic>
#include <cstddef>
#include <functional>
#include <span>
#include <vector>

namespace JobSystem { class WorkStealingThreadPool; }
namespace GameEngine::Mathematics { struct WorldPosition; }

namespace GameEngine::TerrainECS
{

struct GpuSectorSplit;
struct TerrainHeightBakePush;
struct TileCoord;

// The smallest rect that holds both `a` and `b`.
BakeBandRegion UnionOf(const BakeBandRegion& a, const BakeBandRegion& b);

// The sample `value` falls on along an axis of `samples` samples spanning `size` from `origin`,
// rounded down or up: the edge of the sample rectangle that covers a world-space bound. The value
// is clamped to the axis first: a global region's bounds are infinite, and an infinity must never
// be converted to an integer.
int32 AxisSample(float32 value, float32 origin, float32 size, uint32 samples, bool roundUp);

// The world position of each sample in [first, last] of page level `level` along one axis of a tiled
// terrain. Level-L sample s is level-0 sample s * 2^L, placed from the tile that owns it, so a shared
// sample takes the position of the later tile, as every tile and page bake places it.
std::vector<float32> OwnerTilePositions(uint32 first, uint32 last, uint32 level, uint32 tileSamples, uint32 tiles,
                                        float32 terrainOrigin, float32 tileWorldSize);

// The exact world position of grid sample `index` along one axis, `spacing` meters apart from sample 0 at `origin`, in
// double. The one rule of a lattice sample's exact position: a modifier sample past the near band takes it.
inline float64 ExactGridPosition(float64 origin, float32 spacing, int64 index)
{
    return origin + static_cast<float64>(index) * static_cast<float64>(spacing);
}

// The exact world position of the first sample of tile `coord` (Y 0), on a lattice of tiles `tileSize` meters wide
// whose exact corner is `exactCorner` (Y unused).
Mathematics::WorldPosition ExactTileCorner(const Mathematics::WorldPosition& exactCorner, float32 tileSize,
                                           TileCoord coord);

// The split of `exact` on X and Z for the GPU bake kernel (GpuSectorSplit, WorldPosition::ToSector).
GpuSectorSplit SplitForGpuBake(const Mathematics::WorldPosition& exact);

// Writes the splits of a tile's first sample (`first`) and of the next tile's first sample (`end`) into `push`. Both
// come from SplitForGpuBake of ExactTileCorner, so the two tiles of a boundary hold its split bit for bit. `end`'s
// sector is not below `first`'s on either axis and less than 2^kExactEndSectorStepBits above it.
void SetGpuBakeTileSplits(TerrainHeightBakePush& push, const GpuSectorSplit& first, const GpuSectorSplit& end);

// The same samples in world meters, exact, for a terrain whose exact corner is `exactCorner` (TerrainCorner::ExactX):
// a sample past the near band takes its position from it (SampleFrameOf).
std::vector<float64> OwnerTileExactPositions(uint32 first, uint32 last, uint32 level, uint32 tileSamples, uint32 tiles,
                                             float64 exactCorner, float32 tileWorldSize);

// The exact world positions (ExactGridPosition) of `count` grid samples `spacing` meters apart along one axis, sample
// 0 at `exactOrigin`.
std::vector<float64> ExactGridPositions(float64 exactOrigin, float32 spacing, uint32 count);

// The exact positions (ExactGridPositions) of the columns and rows of a width x height grid lattice that spans
// (sizeX, sizeZ) meters from (originX, originZ) in its bake frame, sample (0, 0) at `exactOrigin` (Y unused). Leaves
// both empty when the lattice is inside the near band (LatticeInNearBand): its bake reads no exact position.
void FillExactGridAxes(float32 originX, float32 originZ, float32 sizeX, float32 sizeZ,
                       const Mathematics::WorldPosition& exactOrigin, uint32 width, uint32 height,
                       std::vector<float64>& outX, std::vector<float64>& outZ);

// The side of the cells that a region bake divides its ground into (MakeDisjointRects), in samples: narrow enough that a
// road across a tile bakes the cells along it, wide enough that a cell's border rows stay a small part of its work.
inline constexpr int32 kGroundCellSamples = 16;

// Replaces `rects`, which can overlap, by rects that share no sample and hold every sample of them, so bands on several
// workers never write one sample. Each is the bounds of the samples covered in neighboring cells of `cellSamples`
// samples a side: a chain of rects gives the cells along it, not its bounding box. One rect stays as it is.
void MakeDisjointRects(std::vector<BakeBandRegion>& rects, int32 cellSamples);

// Row-band height for splitting a large bake across pool workers (RunRowBands). A wide bake is
// dominated by per-texel evaluation that is a pure function of the sample's world position, so
// partitioning a region's rows is byte-identical to one whole-region call (the region-vs-full
// oracles lock it) while keeping every worker busy.
inline constexpr int32 kBakeBandRows = 32;

// A splat band measures its rows plus the border box radius r above and below them. Bands of at
// least 8r rows (ShortLastBand::JoinsPrevious) keep that extra at a quarter of the band's rows or
// less, at every radius.
inline constexpr int32 kSplatBandRowsPerBoxRadius = 8;

// The row-band height of a splat bake whose border box reaches `boxRadius` samples.
int32 SplatBandRows(uint32 boxRadius);

// What RunRowBands does with the rows that are left after the last full band of a region.
enum class ShortLastBand : uint8
{
    Kept,          // They make a band of their own.
    JoinsPrevious, // They join the band before them: a region of bandRows rows or more has no shorter band.
};

// The least texels that a pass gives to the pool. At about 3,000 a road already gains time, and a circle, which has the
// cheapest texels, loses none. A brush dab, about 2,000 texels a tile, stays on the calling thread.
inline constexpr uint64 kParallelBakeMinTexels = 4u * 1024u;

// Applies rowFn(regionIndex, minX, maxX, z0, z1) to disjoint bands of `bandRows` rows, legal from a pool worker: on the
// pool from kParallelBakeMinTexels texels, else on this thread, each region whole, or in bands with `cancel`. No band
// starts once `cancel` is set. Returns the number of pool bands, else 0. `shortLastBand` places a region's last rows.
uint32 RunRowBands(JobSystem::WorkStealingThreadPool* pool, std::span<const BakeBandRegion> regions, int32 bandRows,
                   ShortLastBand shortLastBand,
                   const std::function<void(std::size_t, int32, int32, int32, int32)>& rowFn,
                   const std::atomic<bool>* cancel = nullptr);

} // namespace GameEngine::TerrainECS
