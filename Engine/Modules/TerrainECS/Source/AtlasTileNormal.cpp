#include "AtlasTileNormal.h"

#include "TerrainECS/TerrainService.h"
#include "Core/CpuProfiler.h"

namespace GameEngine::TerrainECS
{

namespace
{
// A tile counts as a normal's neighbor only when it is Full and its heights are `tileRes` wide.
bool IsFullNeighbor(const TerrainTileData* tile, uint32 tileRes)
{
    return tile && tile->LodState == TileLodState::Full && tile->Heightfield().GetWidth() == tileRes;
}

const Terrain::HeightfieldData* FindFullNeighborHeights(const TiledTerrainData& tiled, TileCoord coord,
                                                        uint32 tileRes)
{
    const auto it = tiled.Tiles.find(coord);
    if (it == tiled.Tiles.end() || !IsFullNeighbor(it->second.get(), tileRes))
        return nullptr;
    return &it->second->Heightfield();
}

// One axis side of a tile: the offset to the neighbor on that side, and the neighbor's edge that
// touches the tile (a column or a row, at the neighbor's first or last sample).
struct AtlasNeighborSide
{
    int32 OffsetX = 0;
    int32 OffsetZ = 0;
    bool EdgeIsColumn = false;
    bool EdgeIsLast = false;
};

constexpr AtlasNeighborSide kAtlasNeighborSides[] = {
    {-1, 0, true, true},   // the left neighbor's last column
    {1, 0, true, false},   // the right neighbor's first column
    {0, -1, false, true},  // the up neighbor's last row
    {0, 1, false, false},  // the down neighbor's first row
};
} // namespace

AtlasNormalNeighbors FindAtlasNormalNeighbors(const TiledTerrainData& tiled, TileCoord coord, uint32 tileRes)
{
    return AtlasNormalNeighbors{FindFullNeighborHeights(tiled, {coord.X - 1, coord.Z}, tileRes),
                                FindFullNeighborHeights(tiled, {coord.X + 1, coord.Z}, tileRes),
                                FindFullNeighborHeights(tiled, {coord.X, coord.Z - 1}, tileRes),
                                FindFullNeighborHeights(tiled, {coord.X, coord.Z + 1}, tileRes)};
}

InlineVector<AtlasNormalEdgeStrip, 4> RegenerateAtlasNeighborEdgeNormals(TiledTerrainData& tiled,
                                                                         const AtlasSlotPool& pool, TileCoord coord,
                                                                         uint32 tileRes, float32 tileWorldSize,
                                                                         float32 heightScale)
{
    InlineVector<AtlasNormalEdgeStrip, 4> strips;
    const int32 last = static_cast<int32>(tileRes) - 1;
    for (const AtlasNeighborSide& side : kAtlasNeighborSides)
    {
        const TileCoord neighborCoord{coord.X + side.OffsetX, coord.Z + side.OffsetZ};
        const auto it = tiled.Tiles.find(neighborCoord);
        if (it == tiled.Tiles.end() || !IsFullNeighbor(it->second.get(), tileRes))
            continue;
        const AtlasSlotRef ref = pool.Find(neighborCoord);
        if (!ref.IsResident())
            continue;
        TerrainTileData& neighbor = *it->second;
        const bool normalSeeded = neighbor.Normalmap.size() == static_cast<size_t>(tileRes) * tileRes * 4u &&
                                  neighbor.NormalmapWidth == tileRes && neighbor.NormalmapHeight == tileRes;
        if (!normalSeeded)
            continue;

        const int32 edge = side.EdgeIsLast ? last : 0;
        const AtlasNormalEdgeStrip strip =
            side.EdgeIsColumn ? AtlasNormalEdgeStrip{neighborCoord, &neighbor, ref.Slot, edge, 0, edge, last}
                              : AtlasNormalEdgeStrip{neighborCoord, &neighbor, ref.Slot, 0, edge, last, edge};
        const AtlasNormalNeighbors neighbors = FindAtlasNormalNeighbors(tiled, neighborCoord, tileRes);
        GE_CPU_PROFILE_SCOPE("Terrain.NormalRegen.NeighborEdge");
        GenerateNormalmapRegionFromHeightfield(neighbor.Heightfield(), tileWorldSize, tileWorldSize, heightScale,
                                               neighbor.Normalmap, strip.MinX, strip.MinZ, strip.MaxX, strip.MaxZ,
                                               neighbors.Left, neighbors.Right, neighbors.Up, neighbors.Down);
        strips.PushBack(strip);
    }
    return strips;
}

void RegenerateAtlasTileNormal(TerrainTileData& tile, float32 tileWorldSize, float32 heightScale,
                               const AtlasNormalNeighbors& neighbors)
{
    const uint32 res = tile.Heightfield().GetWidth();
    const bool normalSeeded = tile.Normalmap.size() == static_cast<size_t>(res) * res * 4u &&
                              tile.NormalmapWidth == res && tile.NormalmapHeight == res;
    const Terrain::HeightfieldData* nL = neighbors.Left;
    const Terrain::HeightfieldData* nR = neighbors.Right;
    const Terrain::HeightfieldData* nU = neighbors.Up;
    const Terrain::HeightfieldData* nD = neighbors.Down;
    if (!normalSeeded || tile.NormalmapVersion != tile.HeightfieldVersion)
    {
        GE_CPU_PROFILE_SCOPE("Terrain.NormalRegen.Whole");
        GenerateNormalmapFromHeightfield(tile.Heightfield(), tileWorldSize, tileWorldSize, heightScale, tile.Normalmap,
                                         tile.NormalmapWidth, tile.NormalmapHeight, nL, nR, nU, nD);
        return;
    }

    // The streaming job's normal is current for these heights: only its edge texels read the
    // neighbors. The ring is the top and bottom rows, then the left and right columns between them.
    GE_CPU_PROFILE_SCOPE("Terrain.NormalRegen.Border");
    const int32 last = static_cast<int32>(res) - 1;
    GenerateNormalmapRegionFromHeightfield(tile.Heightfield(), tileWorldSize, tileWorldSize, heightScale,
                                           tile.Normalmap, 0, 0, last, 0, nL, nR, nU, nD);
    GenerateNormalmapRegionFromHeightfield(tile.Heightfield(), tileWorldSize, tileWorldSize, heightScale,
                                           tile.Normalmap, 0, last, last, last, nL, nR, nU, nD);
    GenerateNormalmapRegionFromHeightfield(tile.Heightfield(), tileWorldSize, tileWorldSize, heightScale,
                                           tile.Normalmap, 0, 1, 0, last - 1, nL, nR, nU, nD);
    GenerateNormalmapRegionFromHeightfield(tile.Heightfield(), tileWorldSize, tileWorldSize, heightScale,
                                           tile.Normalmap, last, 1, last, last - 1, nL, nR, nU, nD);
}

} // namespace GameEngine::TerrainECS
