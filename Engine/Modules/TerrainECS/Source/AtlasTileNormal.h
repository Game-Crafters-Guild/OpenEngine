#pragma once

#include "TerrainECS/AtlasSlotPool.h"
#include "Types/InlineVector.h"
#include "Types/Types.h"

namespace GameEngine::Terrain
{
class HeightfieldData;
}

namespace GameEngine::TerrainECS
{

struct TerrainTileData;
struct TiledTerrainData;

/// The Full neighbors a tile's normal reads at its edges, so adjacent atlas slots and adjacent tiles of the
/// unified map share bit-equal boundary normals. A null neighbor gives a one-sided difference at that edge.
struct TileNormalNeighbors
{
    const Terrain::HeightfieldData* Left = nullptr;
    const Terrain::HeightfieldData* Right = nullptr;
    const Terrain::HeightfieldData* Up = nullptr;
    const Terrain::HeightfieldData* Down = nullptr;
};

/// One edge strip of a neighbor's persistent normal that `RegenerateAtlasNeighborEdgeNormals`
/// regenerated: the neighbor tile, its atlas slot, and the strip as an inclusive tile-local rect.
struct AtlasNormalEdgeStrip
{
    TileCoord Coord{};
    const TerrainTileData* Tile = nullptr;
    uint32 Slot = 0;
    int32 MinX = 0;
    int32 MinZ = 0;
    int32 MaxX = 0;
    int32 MaxZ = 0;
};

/// The axis neighbors of the tile at `coord` that a normal reads at the shared edge. A neighbor
/// counts only when it is Full and its heights are `tileRes` wide, so its edge samples align
/// with the tile's. Up is the tile at Z - 1 and Down the tile at Z + 1.
TileNormalNeighbors FindTileNormalNeighbors(const TiledTerrainData& tiled, TileCoord coord, uint32 tileRes);

/// Brings a Full tile's persistent normal (`tile.Normalmap`) up to date with its heights and its
/// neighbors, for a whole atlas slot patch or a whole tile upload to the unified map. When the
/// normal is the streaming job's for these very heights (`NormalmapVersion == HeightfieldVersion`, which holds only for a normal made at the component's
/// height scale), only its border ring is regenerated: the interior reads no neighbor.
/// Otherwise the whole normal is regenerated from the heights. `tileWorldSize` is the tile's
/// extent in meters.
void RegenerateTileNormal(TerrainTileData& tile, float32 tileWorldSize, float32 heightScale,
                          const TileNormalNeighbors& neighbors);

/// After the tile at `coord` gets a normal from its Full heights, regenerates the one shared
/// edge strip of each axis neighbor that is Full, resident in `pool` and has a persistent
/// normal. Each strip reads the neighbor's current Full neighbors, so both copies of a shared
/// edge normal are bit-equal whichever tile turned Full first. The caller uploads each returned
/// strip (at most four) to its slot.
InlineVector<AtlasNormalEdgeStrip, 4> RegenerateAtlasNeighborEdgeNormals(TiledTerrainData& tiled,
                                                                         const AtlasSlotPool& pool, TileCoord coord,
                                                                         uint32 tileRes, float32 tileWorldSize,
                                                                         float32 heightScale);

} // namespace GameEngine::TerrainECS
