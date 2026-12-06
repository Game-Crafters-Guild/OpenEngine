#pragma once

#include "TerrainECS/ModifierBakeInputs.h"

#include <atomic>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine::TerrainECS
{

/// The parts of one tile that a ComposeTile call makes, in this order: the heights, the splat and the normals. The frame's
/// full bake asks for the heights only, its coarse pass for a coarse tile's splat only.
struct TileComposeRequest
{
    float32 TileWorldOriginX = 0.0f; ///< World-space corner of the tile.
    float32 TileWorldOriginZ = 0.0f;
    /// The base, then the height modifiers, then the height range. When false, the splat and the normals read the heights
    /// that ComposedTile::Heightfield holds.
    bool Heights = true;
    bool Splat = true;    ///< The surface rules' splat of the whole tile.
    bool Normals = false; ///< The normal map of the heights.
    /// A coarse tile: its rules measure only its own heights, on its own grid, until its full bake replaces it.
    bool Coarse = false;
    /// When set, the compose stops before its next row band and leaves the tile's maps incomplete: the caller
    /// discards them. A streaming job's owner sets it, so that a job nobody will read ends before the pool's join.
    const std::atomic<bool>* CancelRequested = nullptr;
};

/// The maps of one tile, which ComposeTile writes. A compose of the heights sizes Heightfield to the tile's config when its
/// size differs. The caller integrates the result into the tile, and can move the tile's own buffers in and back, so that
/// the compose allocates no map.
struct ComposedTile
{
    Terrain::HeightfieldData Heightfield;
    std::vector<uint8> Splatmap; ///< Sized to Heightfield when its size differs, else only the composed rows change.
    uint32 SplatmapWidth = 0;
    uint32 SplatmapHeight = 0;
    /// The range of the composed heights, as TerrainTileData keeps it: min and max per block, and over the tile.
    std::vector<float32> HeightBlockMinH;
    std::vector<float32> HeightBlockMaxH;
    uint32 HeightBlockDim = 0;
    float32 CachedMinH = 0.0f;
    float32 CachedMaxH = 0.0f;
    std::vector<uint8> Normalmap;
    uint32 NormalmapWidth = 0;
    uint32 NormalmapHeight = 0;
    uint32 HeightBands = 0; ///< Row bands of the height compose on the pool. 0 when it ran on the calling thread.
    uint32 SplatBands = 0;
};

/// Composes the parts of `tile` that `request` names. It reads only its arguments, so any thread can call it; with a
/// pool it runs in row bands, with the same bytes. Past the tile's edge the splat's rules read heights composed from
/// `inputs`, never a resident tile's. The inputs must carry a stack and a height scale (any value but kHeightScaleNotSet).
void ComposeTile(const ModifierBakeInputs& inputs, const TileComposeRequest& request, ComposedTile& tile,
                 ::JobSystem::WorkStealingThreadPool* pool);

} // namespace GameEngine::TerrainECS
