#include "Pathfinding/DetourNavMap.h"
#include "GroundDetail/NavGroundTriangles.h"
#include "GroundDetail/NavTileGroundDetail.h"
#include "Pathfinding/PathBuffer.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Memory/ScratchScope.h"
#include "Types/FlatMap.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <numbers>
#include <span>
#include <vector>

#if GE_PATHFINDING_BACKEND_DETOUR
#include <Recast.h>
#include <DetourCommon.h>
#include <DetourNavMesh.h>
#include <DetourNavMeshBuilder.h>
#include <DetourNavMeshQuery.h>
#endif

namespace GameEngine::Pathfinding
{

// The tallest cell is 0.2 m: finer tracks steps better, coarser loses a 0.4 m step to rounding.
static constexpr float32 kMaxCellHeight = 0.2f;
static constexpr float32 kCellHeightPerCellSize = 0.4f;

#if GE_PATHFINDING_BACKEND_DETOUR

static_assert(sizeof(int) == sizeof(uint32), "Recast API expects int-sized indices");
static_assert(RC_SPAN_MAX_HEIGHT >= 0 &&
                  DetourNavMap::kMaxSpanCells == static_cast<uint32>(RC_SPAN_MAX_HEIGHT),
              "DetourNavMap::kMaxSpanCells must match Recast's RC_SPAN_MAX_HEIGHT");

// Polygons a raycast records on its way.
static constexpr int32 kMaxRaycastPolys = 256;
// Square meters. A point of a detail triangle within 1 mm of a polygon's edge is on that edge.
static constexpr float32 kOnEdgeSquaredMeters = 1.0e-6f;
static constexpr Mathematics::Vector3 kPolySearchExtent{2.0f, 4.0f, 2.0f};
// Search nodes a query may visit: enough for a path across a full chart. A path holds at most one
// polygon for each node, so FindPath's polygon buffer of this size never cuts a path.
static constexpr int32 kQueryNodePool = 65535;

// Recast's demo values, in metres where they are lengths, scaled to the cell size below.
static constexpr float32 kMaxEdgeLengthMetres = 12.0f;
static constexpr float32 kMaxSimplificationError = 1.3f;
static constexpr int32 kMinRegionCells = 64;
static constexpr int32 kMergeRegionCells = 400;
static constexpr int32 kMaxVertsPerPoly = 6;
// Cells beyond the agent radius a tile reads past its edge, so erosion near the edge sees the
// neighbouring geometry.
static constexpr int32 kTileBorderPaddingCells = 3;

namespace
{

// The climb between neighbouring cells: the step, or a Max Slope slope's rise over one cell.
float32 CellClimbFor(const NavMeshSettings& settings)
{
    return WalkableClimb(settings.StepHeight, settings.MaxSlope, settings.CellSize);
}

// The climb rcFilterLedgeSpans tests: it compares the neighbours on both sides of a cell, two cells
// apart, so a slope within Max Slope rises up to twice a cell's climb across them. At the defaults
// (0.5 m cell, 0.4 m step, 45 degrees) the filter would otherwise mark any slope over 21.8 degrees
// as a ledge.
float32 LedgeClimbFor(const NavMeshSettings& settings)
{
    return WalkableClimb(settings.StepHeight, settings.MaxSlope, 2.0f * settings.CellSize);
}

// What the detail mesh takes from the settings. The ground of a cell lies below the top of the cell's span by
// the cell height that the top is rounded up by, and by the rise of a step or of a Max Slope slope across the
// cell's diagonal. The surface rises to a step's edge over the agent's radius in whole cells, one at least.
NavTileGroundDetail::Limits GroundDetailLimitsFor(const NavMeshSettings& settings, const rcConfig& config)
{
    NavTileGroundDetail::Limits limits;
    limits.ReachDown = config.ch + WalkableClimb(settings.StepHeight, settings.MaxSlope,
                                                 std::numbers::sqrt2_v<float32> * config.cs);
    limits.MaxRise = WalkableClimb(0.0f, settings.MaxSlope, 1.0f);
    limits.StepReach = static_cast<float32>(std::max(config.walkableRadius, 1)) * config.cs;
    return limits;
}

// The Recast configuration one tile is built with (appendix E of the navigation surface design), and the
// ledge climb in cells, which rcConfig has no field for. Null, or the refused setting when no int32 holds a
// cell count of the settings or the cell count of a tile's heightfield: Recast indexes cells with int32.
const char* MakeRecastConfig(const NavMeshSettings& settings, rcConfig& outConfig, int32& outLedgeClimbCells)
{
    if (!(settings.CellSize > 0.0f && std::isfinite(settings.CellSize)))
        return "Cell Size is not a positive finite number";
    rcConfig cfg = {};
    cfg.cs = settings.CellSize;
    cfg.ch = DetourNavMap::GetCellHeight(settings);
    cfg.walkableSlopeAngle = settings.MaxSlope;
    int32 ledgeClimbCells = 0;
    if (!Math::TryCeilToInteger(settings.AgentHeight / cfg.ch, cfg.walkableHeight))
        return "Agent Height is not a number, or too large for Cell Size";
    if (!Math::TryFloorToInteger(CellClimbFor(settings) / cfg.ch, cfg.walkableClimb) ||
        !Math::TryFloorToInteger(LedgeClimbFor(settings) / cfg.ch, ledgeClimbCells))
        return "Step Height or Max Slope is not a number, or too large for Cell Size";
    if (!(settings.AgentRadius >= 0.0f))
        return "Agent Radius is negative or not a number";
    if (!Math::TryCeilToInteger(settings.AgentRadius / cfg.cs, cfg.walkableRadius))
        return "Agent Radius is too large for Cell Size";
    if (!Math::TryFloorToInteger(kMaxEdgeLengthMetres / cfg.cs, cfg.maxEdgeLen))
        return "Cell Size is too small";
    // The heightfield's side, its border on both sides included, in float64: for a radius near INT32_MAX
    // cells its square is past int64.
    const float64 side = static_cast<float64>(kNavMeshTileCells) +
                         2.0 * (static_cast<float64>(cfg.walkableRadius) + kTileBorderPaddingCells);
    if (side * side > static_cast<float64>(std::numeric_limits<int32>::max()))
        return "Agent Radius is too large for Cell Size";
    cfg.maxSimplificationError = kMaxSimplificationError;
    cfg.minRegionArea = kMinRegionCells;
    cfg.mergeRegionArea = kMergeRegionCells;
    cfg.maxVertsPerPoly = kMaxVertsPerPoly;
    cfg.tileSize = static_cast<int32>(kNavMeshTileCells);
    cfg.borderSize = cfg.walkableRadius + kTileBorderPaddingCells;
    cfg.width = cfg.tileSize + cfg.borderSize * 2;
    cfg.height = cfg.tileSize + cfg.borderSize * 2;
    outConfig = cfg;
    outLedgeClimbCells = ledgeClimbCells;
    return nullptr;
}

// Why Detour cannot hold `tile`'s bytes safely, or null when it can. Detour's addTile and its queries
// take the header's counts and every index in the data as they are, so each is checked here: the
// header, the section sizes summed in Detour's layout against the bytes, the coordinates against the
// key, and every polygon vertex, neighbour, detail and bounding-volume index against its array.
const char* RefuseTileData(const NavMeshTileData& tile)
{
    const std::vector<uint8>& data = tile.Data;
    if (data.size() < sizeof(dtMeshHeader))
        return "the tile is shorter than its header";
    dtMeshHeader header;
    std::memcpy(&header, data.data(), sizeof(header));
    if (header.magic != DT_NAVMESH_MAGIC || header.version != DT_NAVMESH_VERSION)
        return "the tile is not Detour tile data of this version";
    if (header.x != tile.Key.X || header.y != tile.Key.Z || header.layer != 0)
        return "the tile's coordinates are not its key's";
    const int32 counts[] = {header.polyCount, header.vertCount, header.maxLinkCount, header.detailMeshCount,
                            header.detailVertCount, header.detailTriCount, header.bvNodeCount};
    for (const int32 count : counts)
        if (count < 0 || count > (1 << 20))
            return "a count in the tile's header is out of range";
    if (header.polyCount > static_cast<int32>(DetourNavMap::kMaxPolygonsPerTile) || header.maxLinkCount < 1 ||
        header.detailMeshCount != header.polyCount || header.offMeshConCount != 0 || header.offMeshBase != header.polyCount)
        return "the tile's header does not describe a tile this engine builds";

    const size_t headerSize = static_cast<size_t>(dtAlign4(sizeof(dtMeshHeader)));
    const size_t vertsSize = static_cast<size_t>(dtAlign4(sizeof(float) * 3 * header.vertCount));
    const size_t polysSize = static_cast<size_t>(dtAlign4(sizeof(dtPoly) * header.polyCount));
    const size_t linksSize = static_cast<size_t>(dtAlign4(sizeof(dtLink) * header.maxLinkCount));
    const size_t detailMeshesSize = static_cast<size_t>(dtAlign4(sizeof(dtPolyDetail) * header.detailMeshCount));
    const size_t detailVertsSize = static_cast<size_t>(dtAlign4(sizeof(float) * 3 * header.detailVertCount));
    const size_t detailTrisSize = static_cast<size_t>(dtAlign4(sizeof(unsigned char) * 4 * header.detailTriCount));
    const size_t bvTreeSize = static_cast<size_t>(dtAlign4(sizeof(dtBVNode) * header.bvNodeCount));
    if (headerSize + vertsSize + polysSize + linksSize + detailMeshesSize + detailVertsSize + detailTrisSize +
            bvTreeSize !=
        data.size())
        return "the tile's sections do not add up to its size";

    const uint8* polysAt = data.data() + headerSize + vertsSize;
    const uint8* detailMeshesAt = polysAt + polysSize + linksSize;
    const uint8* detailTrisAt = detailMeshesAt + detailMeshesSize + detailVertsSize;
    const uint8* bvTreeAt = detailTrisAt + detailTrisSize;
    for (int32 p = 0; p < header.polyCount; ++p)
    {
        dtPoly poly;
        std::memcpy(&poly, polysAt + sizeof(dtPoly) * p, sizeof(poly));
        if (poly.vertCount < 3 || poly.vertCount > DT_VERTS_PER_POLYGON || poly.getType() != DT_POLYTYPE_GROUND)
            return "a polygon of the tile is malformed";
        for (uint32 v = 0; v < poly.vertCount; ++v)
        {
            if (poly.verts[v] >= header.vertCount)
                return "a polygon of the tile names a vertex it does not have";
            const uint16 neighbour = poly.neis[v];
            if (neighbour != 0 && (neighbour & DT_EXT_LINK) == 0 && neighbour > header.polyCount)
                return "a polygon of the tile names a neighbor it does not have";
        }
        dtPolyDetail detail;
        std::memcpy(&detail, detailMeshesAt + sizeof(dtPolyDetail) * p, sizeof(detail));
        if (static_cast<uint64>(detail.vertBase) + detail.vertCount > static_cast<uint64>(header.detailVertCount) ||
            static_cast<uint64>(detail.triBase) + detail.triCount > static_cast<uint64>(header.detailTriCount))
            return "a detail mesh of the tile lies outside its arrays";
        for (uint32 t = 0; t < detail.triCount; ++t)
        {
            const uint8* triangle = detailTrisAt + 4 * (static_cast<size_t>(detail.triBase) + t);
            for (int32 corner = 0; corner < 3; ++corner)
                if (triangle[corner] >= poly.vertCount + detail.vertCount)
                    return "a detail triangle of the tile names a vertex it does not have";
        }
    }
    for (int32 n = 0; n < header.bvNodeCount; ++n)
    {
        dtBVNode node;
        std::memcpy(&node, bvTreeAt + sizeof(dtBVNode) * n, sizeof(node));
        if (node.i >= header.polyCount || node.i < -header.bvNodeCount)
            return "a bounding-volume node of the tile names a polygon it does not have";
    }
    return nullptr;
}

// Owns the Recast intermediates of one tile build and frees them on every exit path.
struct TileBuildScratch
{
    rcHeightfield* Heightfield = nullptr;
    rcCompactHeightfield* Compact = nullptr;
    rcContourSet* Contours = nullptr;
    rcPolyMesh* PolyMesh = nullptr;

    ~TileBuildScratch()
    {
        rcFreeHeightField(Heightfield);
        rcFreeCompactHeightfield(Compact);
        rcFreeContourSet(Contours);
        rcFreePolyMesh(PolyMesh);
    }
};

} // namespace

struct DetourNavMap::Impl
{
    NavMeshSettings Settings;
    NavMeshChart Chart;
    dtNavMesh* NavMesh = nullptr;
    dtNavMeshQuery* NavQuery = nullptr;
    dtQueryFilter Filter;
    // Pool slots no tile holds, freed longest ago first: AddTile takes the front and RemoveTile
    // appends, so a slot (and the salt of its references) is reused as late as the pool allows.
    std::deque<int32> FreeSlots;
    // Each held tile as it was added, in key order. Detour links a tile in its own copy of the bytes,
    // so these are the bytes a file keeps: the same for the same build whatever the mesh around it.
    FlatMap<NavTileKey, NavMeshTileData, NavTileKeyLess> Tiles;
    // FindPath's buffers, kept between calls: path polygons, corners in the chart (x, y, z), the polygon that the
    // path enters at each corner, corners in the world.
    // One thread at a time queries a map: NavigationPathfindingSystem in its exclusive update, or the editor's find_path
    // handler on the main thread before the frame's systems start (their waves join before the step ends).
    std::vector<dtPolyRef> PathPolys;
    std::vector<float32> StraightPath;
    std::vector<dtPolyRef> StraightPathPolys;
    std::vector<Mathematics::WorldPosition> PathPoints;

    // Rebuilt from the tiles on first access after AddTile or RemoveTile changed them.
    mutable std::vector<float32> DebugVertices;
    mutable std::vector<uint32> DebugIndices;
    mutable std::vector<uint32> DebugBoundaryIndices;
    mutable bool DebugMeshDirty = true;
    mutable uint64 DebugMeshVersion = 0;

    ~Impl()
    {
        if (NavQuery)
        {
            dtFreeNavMeshQuery(NavQuery);
            NavQuery = nullptr;
        }
        if (NavMesh)
        {
            dtFreeNavMesh(NavMesh);
            NavMesh = nullptr;
        }
    }

    bool CreateQuery()
    {
        NavQuery = dtAllocNavMeshQuery();
        if (!NavQuery)
            return false;
        if (dtStatusFailed(NavQuery->init(NavMesh, kQueryNodePool)))
        {
            dtFreeNavMeshQuery(NavQuery);
            NavQuery = nullptr;
            return false;
        }
        return true;
    }

    // `local` is a point in one of Detour's float buffers.
    Mathematics::WorldPosition ToWorld(const float32* local) const
    {
        return Chart.ToWorld(Mathematics::Vector3(local[0], local[1], local[2]));
    }

    // An edge with no polygon across it: no neighbour inside the tile, and a tile-border edge whose
    // neighbouring tile linked no polygon to it.
    static bool IsBoundaryEdge(const dtMeshTile& tile, const dtPoly& poly, int32 edge)
    {
        const uint16 neighbour = poly.neis[edge];
        if (neighbour == 0)
            return true;
        if ((neighbour & DT_EXT_LINK) == 0)
            return false;
        for (uint32 link = poly.firstLink; link != DT_NULL_LINK; link = tile.links[link].next)
            if (tile.links[link].edge == edge)
                return false;
        return true;
    }

    void RefreshDebugMesh() const
    {
        if (!DebugMeshDirty)
            return;
        DebugMeshDirty = false;
        static std::atomic<uint64> s_DebugMeshVersions{0};
        DebugMeshVersion = ++s_DebugMeshVersions;
        DebugVertices.clear();
        DebugIndices.clear();
        DebugBoundaryIndices.clear();

        if (!NavMesh)
            return;

        // Extract debug geometry from the navmesh (use const pointer to
        // select the public const overload of getTile).
        const dtNavMesh* navMeshConst = NavMesh;
        for (int32 tileIndex = 0; tileIndex < navMeshConst->getMaxTiles(); ++tileIndex)
        {
            const dtMeshTile* tile = navMeshConst->getTile(tileIndex);
            if (!tile || !tile->header)
                continue;

            // A tile's polygon vertices, then its detail vertices: a detail triangle names both.
            const uint32 baseVertex = static_cast<uint32>(DebugVertices.size() / 3);
            AppendDebugVertices({tile->verts, static_cast<size_t>(tile->header->vertCount) * 3});
            AppendDebugVertices({tile->detailVerts, static_cast<size_t>(tile->header->detailVertCount) * 3});

            for (int32 polygon = 0; polygon < tile->header->polyCount; ++polygon)
            {
                const dtPoly& poly = tile->polys[polygon];
                if (poly.getType() == DT_POLYTYPE_OFFMESH_CONNECTION)
                    continue;

                // The polygon's detail triangles: the surface that an agent stands on.
                const dtPolyDetail& detail = tile->detailMeshes[polygon];
                for (uint32 detailTriangle = 0; detailTriangle < detail.triCount; ++detailTriangle)
                {
                    const uint8* triangle = &tile->detailTris[(detail.triBase + detailTriangle) * 4];
                    std::array<uint32, 3> corners{};
                    for (uint32 corner = 0; corner < 3; ++corner)
                    {
                        corners[corner] = triangle[corner] < poly.vertCount
                                              ? poly.verts[triangle[corner]]
                                              : tile->header->vertCount + detail.vertBase + triangle[corner] - poly.vertCount;
                    }
                    for (uint32 side = 0; side < 3; ++side)
                    {
                        const uint32 from = corners[side];
                        const uint32 to = corners[(side + 1) % 3];
                        DebugIndices.push_back(baseVertex + from);
                        if ((dtGetDetailTriEdgeFlags(triangle[3], static_cast<int32>(side)) & DT_DETAIL_EDGE_BOUNDARY) == 0 ||
                            !IsOnBoundaryEdge(*tile, poly, TileVertex(*tile, from), TileVertex(*tile, to)))
                            continue;
                        DebugBoundaryIndices.push_back(baseVertex + from);
                        DebugBoundaryIndices.push_back(baseVertex + to);
                    }
                }
            }
        }
    }

    // Appends a tile's vertices, X, Y and Z of each in `coordinates`, to the debug mesh in world meters.
    void AppendDebugVertices(std::span<const float32> coordinates) const
    {
        for (size_t first = 0; first + 3 <= coordinates.size(); first += 3)
        {
            // The debug mesh holds 32-bit world values: the marked narrowing of each vertex.
            const Mathematics::Vector3 world = ToWorld(&coordinates[first]) - Mathematics::WorldPosition{};
            DebugVertices.insert(DebugVertices.end(), world.v, world.v + 3);
        }
    }

    // Vertex `index` of a tile, counted as the debug mesh counts: the polygon vertices, then the detail vertices.
    static Mathematics::Vector3 TileVertex(const dtMeshTile& tile, uint32 index)
    {
        const uint32 polygonVertices = static_cast<uint32>(tile.header->vertCount);
        const std::span<const float32> coordinates =
            index < polygonVertices ? std::span<const float32>(&tile.verts[index * 3], 3)
                                    : std::span<const float32>(&tile.detailVerts[(index - polygonVertices) * 3], 3);
        return {coordinates[0], coordinates[1], coordinates[2]};
    }

    // True when the segment from `from` to `to`, a side of a detail triangle on its polygon's outline, lies on
    // an edge of the polygon that has no polygon across it.
    static bool IsOnBoundaryEdge(const dtMeshTile& tile, const dtPoly& poly, const Mathematics::Vector3& from,
                                 const Mathematics::Vector3& to)
    {
        for (int32 edge = 0; edge < static_cast<int32>(poly.vertCount); ++edge)
        {
            const float32* start = &tile.verts[poly.verts[edge] * 3];
            const float32* end = &tile.verts[poly.verts[(edge + 1) % poly.vertCount] * 3];
            float32 along = 0.0f;
            if (dtDistancePtSegSqr2D(from.v, start, end, along) < kOnEdgeSquaredMeters &&
                dtDistancePtSegSqr2D(to.v, start, end, along) < kOnEdgeSquaredMeters)
                return IsBoundaryEdge(tile, poly, edge);
        }
        return false;
    }
};

DetourNavMap::DetourNavMap()
    : m_Impl(std::make_unique<Impl>())
{
}

DetourNavMap::~DetourNavMap() = default;
DetourNavMap::DetourNavMap(DetourNavMap&&) noexcept = default;
DetourNavMap& DetourNavMap::operator=(DetourNavMap&&) noexcept = default;

const char* DetourNavMap::RefuseSettings(const NavMeshSettings& settings)
{
    rcConfig config = {};
    int32 ledgeClimbCells = 0;
    return MakeRecastConfig(settings, config, ledgeClimbCells);
}

bool DetourNavMap::Initialize(const NavMeshSettings& settings, const NavMeshChart& chart)
{
    m_Impl = std::make_unique<Impl>();
    rcConfig config = {};
    int32 ledgeClimbCells = 0;
    if (MakeRecastConfig(settings, config, ledgeClimbCells) || !chart.HasIdentityRotation())
        return false;

    // The origin is zero: tiles are built and kept in the chart's frame.
    dtNavMeshParams params = {};
    params.tileWidth = GetTileSize(settings);
    params.tileHeight = params.tileWidth;
    params.maxTiles = static_cast<int32>(kMaxTiles);
    params.maxPolys = static_cast<int32>(kMaxPolygonsPerTile);

    m_Impl->NavMesh = dtAllocNavMesh();
    if (!m_Impl->NavMesh)
        return false;
    if (dtStatusFailed(m_Impl->NavMesh->init(&params)) || !m_Impl->CreateQuery())
    {
        m_Impl = std::make_unique<Impl>();
        return false;
    }
    m_Impl->Settings = settings;
    m_Impl->Chart = chart;
    for (int32 slot = 0; slot < static_cast<int32>(kMaxTiles); ++slot)
        m_Impl->FreeSlots.push_back(slot);
    return true;
}

bool DetourNavMap::IsBuilt() const
{
    return m_Impl && m_Impl->NavMesh != nullptr && m_Impl->NavQuery != nullptr;
}

const NavMeshSettings& DetourNavMap::GetSettings() const
{
    return m_Impl->Settings;
}

const NavMeshChart& DetourNavMap::GetChart() const
{
    return m_Impl->Chart;
}

float32 DetourNavMap::GetTileSize(const NavMeshSettings& settings)
{
    return static_cast<float32>(kNavMeshTileCells) * settings.CellSize;
}

void DetourNavMap::GetTileBounds(const NavMeshSettings& settings, int32 tileX, int32 tileZ, float32& outMinX,
                                 float32& outMinZ, float32& outMaxX, float32& outMaxZ)
{
    const float32 tileSize = GetTileSize(settings);
    outMinX = static_cast<float32>(tileX) * tileSize;
    outMinZ = static_cast<float32>(tileZ) * tileSize;
    outMaxX = outMinX + tileSize;
    outMaxZ = outMinZ + tileSize;
}

float32 DetourNavMap::GetTileBorder(const NavMeshSettings& settings)
{
    const float32 radiusCells = std::ceil(settings.AgentRadius / settings.CellSize);
    return (radiusCells + static_cast<float32>(kTileBorderPaddingCells)) * settings.CellSize;
}

float32 DetourNavMap::GetCellHeight(const NavMeshSettings& settings)
{
    return std::min(kMaxCellHeight, kCellHeightPerCellSize * settings.CellSize);
}

bool DetourNavMap::BuildTile(const NavMeshSettings& settings, const NavTileKey& key, const InputGeometry& geometry,
                             NavMeshTileData& outTile, std::string& outError)
{
    outTile = {};
    outTile.Key = key;
    rcConfig cfg = {};
    int32 ledgeClimbCells = 0;
    if (const char* refusal = MakeRecastConfig(settings, cfg, ledgeClimbCells))
    {
        outError = std::string("the navigation mesh settings are refused: ") + refusal;
        return false;
    }
    if (!geometry.Vertices || geometry.VertexCount == 0 || !geometry.Indices || geometry.TriangleCount == 0)
        return true;

    Mathematics::Vector3 geometryMin;
    Mathematics::Vector3 geometryMax;
    rcCalcBounds(geometry.Vertices, static_cast<int32>(geometry.VertexCount), geometryMin.v, geometryMax.v);
    float32 minX = 0.0f, minZ = 0.0f, maxX = 0.0f, maxZ = 0.0f;
    GetTileBounds(settings, key.X, key.Z, minX, minZ, maxX, maxZ);
    const float32 border = static_cast<float32>(cfg.borderSize) * cfg.cs;
    cfg.bmin[0] = minX - border;
    cfg.bmin[1] = geometryMin.y;
    cfg.bmin[2] = minZ - border;
    cfg.bmax[0] = maxX + border;
    cfg.bmax[1] = geometryMax.y;
    cfg.bmax[2] = maxZ + border;

    rcContext ctx(false);
    TileBuildScratch scratch;
    scratch.Heightfield = rcAllocHeightfield();
    if (!scratch.Heightfield ||
        !rcCreateHeightfield(&ctx, *scratch.Heightfield, cfg.width, cfg.height, cfg.bmin, cfg.bmax, cfg.cs, cfg.ch))
    {
        outError = "Recast could not allocate the tile's heightfield";
        return false;
    }

    const int32 triCount = static_cast<int32>(geometry.TriangleCount);
    const auto* indices = reinterpret_cast<const int32*>(geometry.Indices);
    std::vector<uint8> triAreas(static_cast<size_t>(triCount), 0);
    rcMarkWalkableTriangles(&ctx, cfg.walkableSlopeAngle, geometry.Vertices, static_cast<int32>(geometry.VertexCount),
                            indices, triCount, triAreas.data());
    if (!rcRasterizeTriangles(&ctx, geometry.Vertices, static_cast<int32>(geometry.VertexCount), indices,
                              triAreas.data(), triCount, *scratch.Heightfield, cfg.walkableClimb))
    {
        outError = "Recast could not rasterize the tile's triangles";
        return false;
    }

    rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *scratch.Heightfield);
    rcFilterLedgeSpans(&ctx, cfg.walkableHeight, ledgeClimbCells, *scratch.Heightfield);
    rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *scratch.Heightfield);

    scratch.Compact = rcAllocCompactHeightfield();
    if (!scratch.Compact ||
        !rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, *scratch.Heightfield,
                                   *scratch.Compact))
    {
        outError = "Recast could not compact the tile's heightfield";
        return false;
    }
    rcFreeHeightField(scratch.Heightfield);
    scratch.Heightfield = nullptr;

    // Carves are cut before erosion, so the agent keeps its radius from them as from a wall.
    // Clamp heights to the heightfield's span range so Recast's int cast never overflows.
    const rcCompactHeightfield& compact = *scratch.Compact;
    const float32 spanMinY = compact.bmin[1];
    const float32 spanMaxY = spanMinY + static_cast<float32>(kMaxSpanCells + 1u) * compact.ch;
    if (geometry.Carves)
    {
        for (uint32 i = 0; i < geometry.CarveCount; ++i)
        {
            const CarvePrism& carve = geometry.Carves[i];
            if (!carve.Points || carve.PointCount < 3 || !std::isfinite(carve.MinY) || !std::isfinite(carve.MaxY))
                continue;
            const float32 clampedMinY = std::max(carve.MinY, spanMinY);
            const float32 clampedMaxY = std::min(carve.MaxY, spanMaxY);
            if (clampedMinY > clampedMaxY)
                continue;
            rcMarkConvexPolyArea(&ctx, carve.Points, static_cast<int32>(carve.PointCount), clampedMinY, clampedMaxY,
                                 RC_NULL_AREA, *scratch.Compact);
        }
    }

    if (!rcErodeWalkableArea(&ctx, cfg.walkableRadius, *scratch.Compact) ||
        !rcBuildDistanceField(&ctx, *scratch.Compact) ||
        !rcBuildRegions(&ctx, *scratch.Compact, cfg.borderSize, cfg.minRegionArea, cfg.mergeRegionArea))
    {
        outError = "Recast could not partition the tile into regions";
        return false;
    }

    scratch.Contours = rcAllocContourSet();
    if (!scratch.Contours ||
        !rcBuildContours(&ctx, *scratch.Compact, cfg.maxSimplificationError, cfg.maxEdgeLen, *scratch.Contours))
    {
        outError = "Recast could not trace the tile's contours";
        return false;
    }

    scratch.PolyMesh = rcAllocPolyMesh();
    if (!scratch.PolyMesh || !rcBuildPolyMesh(&ctx, *scratch.Contours, cfg.maxVertsPerPoly, *scratch.PolyMesh))
    {
        outError = "Recast could not build the tile's polygons";
        return false;
    }

    rcPolyMesh& polyMesh = *scratch.PolyMesh;
    if (polyMesh.npolys == 0)
        return true;
    if (static_cast<uint32>(polyMesh.npolys) > kMaxPolygonsPerTile)
    {
        outError = "the tile has " + std::to_string(polyMesh.npolys) + " polygons and a tile holds " +
                   std::to_string(kMaxPolygonsPerTile) + ": raise Cell Size";
        return false;
    }
    for (int32 i = 0; i < polyMesh.npolys; ++i)
        polyMesh.flags[i] = 1;

    // The polygons take their heights from the tile's triangles, not from the voxels: an agent stands at the
    // height that Detour reads from the detail mesh.
    Memory::ScratchScope gridStorage;
    const NavGroundTriangles ground(gridStorage, {geometry.Vertices, static_cast<size_t>(geometry.VertexCount) * 3},
                                    {geometry.Indices, static_cast<size_t>(geometry.TriangleCount) * 3},
                                    Mathematics::Vector3(cfg.bmin[0], cfg.bmin[1], cfg.bmin[2]), cfg.cs, cfg.width,
                                    cfg.height);
    const NavTileGroundDetail groundDetail(polyMesh, *scratch.Compact, ground, GroundDetailLimitsFor(settings, cfg));

    dtNavMeshCreateParams params = {};
    params.vertCount = polyMesh.nverts;
    params.polys = polyMesh.polys;
    params.polyAreas = polyMesh.areas;
    params.polyFlags = polyMesh.flags;
    params.polyCount = polyMesh.npolys;
    params.nvp = polyMesh.nvp;
    params.walkableHeight = settings.AgentHeight;
    params.walkableRadius = settings.AgentRadius;
    params.walkableClimb = CellClimbFor(settings);
    params.tileX = key.X;
    params.tileY = key.Z;
    params.tileLayer = 0;
    rcVcopy(params.bmin, polyMesh.bmin);
    rcVcopy(params.bmax, polyMesh.bmax);
    params.cs = cfg.cs;
    groundDetail.DescribeHeights(params);
    params.buildBvTree = true;

    uint8* navData = nullptr;
    int32 navDataSize = 0;
    if (!dtCreateNavMeshData(&params, &navData, &navDataSize))
    {
        outError = "Detour refused the tile's polygons";
        return false;
    }
    outTile.Data.assign(navData, navData + navDataSize);
    outTile.PolygonCount = static_cast<uint32>(polyMesh.npolys);
    dtFree(navData);
    return true;
}

bool DetourNavMap::AddTile(const NavMeshTileData& tile, std::string* outRefusal)
{
    if (!IsBuilt())
        return false;
    if (!tile.Data.empty())
    {
        const char* refusal = RefuseTileData(tile);
        if (refusal)
        {
            if (outRefusal)
                *outRefusal = refusal;
            return false;
        }
    }
    RemoveTile(tile.Key);
    if (tile.Data.empty())
    {
        // No walkable area: Detour holds nothing, the map keeps the key and the content hash.
        m_Impl->Tiles.InsertOrAssign(tile.Key, tile);
        return true;
    }
    if (m_Impl->FreeSlots.empty())
        return false;

    // Detour owns and frees the data it is given (DT_TILE_FREE_DATA), so it gets its own copy.
    auto* data = static_cast<uint8*>(dtAlloc(static_cast<int32>(tile.Data.size()), DT_ALLOC_PERM));
    if (!data)
        return false;
    std::memcpy(data, tile.Data.data(), tile.Data.size());
    // A tile reference naming the slot and its current salt makes Detour place the tile there.
    dtNavMesh& navMesh = *m_Impl->NavMesh;
    const int32 slot = m_Impl->FreeSlots.front();
    const dtMeshTile* slotTile = static_cast<const dtNavMesh&>(navMesh).getTile(slot);
    const dtTileRef slotRef = navMesh.encodePolyId(slotTile->salt, static_cast<uint32>(slot), 0);
    if (dtStatusFailed(
            navMesh.addTile(data, static_cast<int32>(tile.Data.size()), DT_TILE_FREE_DATA, slotRef, nullptr)))
    {
        dtFree(data);
        return false;
    }
    m_Impl->FreeSlots.pop_front();
    m_Impl->Tiles.InsertOrAssign(tile.Key, tile);
    m_Impl->DebugMeshDirty = true;
    return true;
}

bool DetourNavMap::RemoveTile(const NavTileKey& key)
{
    if (!IsBuilt())
        return false;
    dtNavMesh& navMesh = *m_Impl->NavMesh;
    const dtTileRef ref = navMesh.getTileRefAt(key.X, key.Z, 0);
    if (ref)
    {
        if (dtStatusFailed(navMesh.removeTile(ref, nullptr, nullptr)))
            return false;
        m_Impl->FreeSlots.push_back(static_cast<int32>(navMesh.decodePolyIdTile(ref)));
        m_Impl->DebugMeshDirty = true;
    }
    return m_Impl->Tiles.Erase(key) || ref != 0;
}

uint32 DetourNavMap::GetTileCount() const
{
    if (!IsBuilt())
        return 0;
    const dtNavMesh* navMesh = m_Impl->NavMesh;
    uint32 count = 0;
    for (int32 i = 0; i < navMesh->getMaxTiles(); ++i)
    {
        const dtMeshTile* tile = navMesh->getTile(i);
        if (tile && tile->header)
            ++count;
    }
    return count;
}

uint32 DetourNavMap::GetPolygonCount() const
{
    if (!IsBuilt())
        return 0;
    const dtNavMesh* navMesh = m_Impl->NavMesh;
    uint32 count = 0;
    for (int32 i = 0; i < navMesh->getMaxTiles(); ++i)
    {
        const dtMeshTile* tile = navMesh->getTile(i);
        if (tile && tile->header)
            count += static_cast<uint32>(tile->header->polyCount);
    }
    return count;
}

uint64 DetourNavMap::GetTileDataBytes() const
{
    if (!IsBuilt())
        return 0;
    const dtNavMesh* navMesh = m_Impl->NavMesh;
    uint64 bytes = 0;
    for (int32 i = 0; i < navMesh->getMaxTiles(); ++i)
    {
        const dtMeshTile* tile = navMesh->getTile(i);
        if (tile && tile->header)
            bytes += static_cast<uint64>(tile->dataSize);
    }
    return bytes;
}

void DetourNavMap::CopyTiles(std::vector<NavMeshTileData>& out) const
{
    out.clear();
    if (!IsBuilt())
        return;
    out.reserve(m_Impl->Tiles.Size());
    for (const auto& [key, tile] : m_Impl->Tiles)
        out.push_back(tile);
}

PathStatus DetourNavMap::FindPath(const PathRequest& request, PathBuffer& pathBuffer, PathHandle& outPath) const
{
    if (!IsBuilt())
        return PathStatus::Failed;

    const Mathematics::Vector3 startPos = m_Impl->Chart.ToChart(request.Start);
    const Mathematics::Vector3 endPos = m_Impl->Chart.ToChart(request.End);
    const Mathematics::Vector3 extent(request.AgentRadius * 4.0f, request.AgentHeight, request.AgentRadius * 4.0f);

    dtPolyRef startRef = 0, endRef = 0;
    Mathematics::Vector3 nearestStartPos;
    Mathematics::Vector3 nearestEndPos;

    dtStatus status = m_Impl->NavQuery->findNearestPoly(startPos.v, extent.v, &m_Impl->Filter,
                                                         &startRef, nearestStartPos.v);
    if (dtStatusFailed(status) || startRef == 0)
        return PathStatus::Failed;

    status = m_Impl->NavQuery->findNearestPoly(endPos.v, extent.v, &m_Impl->Filter,
                                                &endRef, nearestEndPos.v);
    if (dtStatusFailed(status) || endRef == 0)
        return PathStatus::Failed;

    std::vector<dtPolyRef>& pathPolys = m_Impl->PathPolys;
    pathPolys.resize(kQueryNodePool);
    int32 pathPolyCount = 0;
    const dtStatus findPathStatus = m_Impl->NavQuery->findPath(
        startRef, endRef, nearestStartPos.v, nearestEndPos.v,
        &m_Impl->Filter, pathPolys.data(), &pathPolyCount, kQueryNodePool);
    if (dtStatusFailed(findPathStatus) || pathPolyCount == 0)
        return PathStatus::Failed;

    // The straight path has at most one corner at each of the pathPolyCount - 1 polygon edges, plus its
    // start and its end. The buffer holds one point more than that.
    const int32 maxStraightPathPoints = pathPolyCount + 2;
    std::vector<float32>& straightPath = m_Impl->StraightPath;
    std::vector<dtPolyRef>& straightPathPolys = m_Impl->StraightPathPolys;
    straightPath.resize(static_cast<std::size_t>(maxStraightPathPoints) * 3);
    straightPathPolys.resize(static_cast<std::size_t>(maxStraightPathPoints));
    int32 straightPathCount = 0;
    const dtStatus straightStatus = m_Impl->NavQuery->findStraightPath(
        nearestStartPos.v, nearestEndPos.v, pathPolys.data(), pathPolyCount, straightPath.data(), nullptr,
        straightPathPolys.data(), &straightPathCount, maxStraightPathPoints);
    if (dtStatusFailed(straightStatus) || straightPathCount == 0)
        return PathStatus::Failed;

    // Detour gives a corner on a polygon's side the height of the line between the side's two vertices. Each
    // corner takes the height of the detail mesh instead, in the polygon that the path enters there; Detour
    // names no polygon for the end, which lies in the path's last one.
    std::vector<Mathematics::WorldPosition>& points = m_Impl->PathPoints;
    points.resize(static_cast<std::size_t>(straightPathCount));
    for (int32 corner = 0; corner < straightPathCount; ++corner)
    {
        const std::size_t first = static_cast<std::size_t>(corner) * 3;
        Mathematics::Vector3 onPath(straightPath[first], straightPath[first + 1], straightPath[first + 2]);
        const dtPolyRef polygon =
            straightPathPolys[corner] != 0 ? straightPathPolys[corner] : pathPolys[pathPolyCount - 1];
        Mathematics::Vector3 onSurface;
        if (dtStatusSucceed(m_Impl->NavQuery->closestPointOnPoly(polygon, onPath.v, onSurface.v, nullptr)))
            onPath.y = onSurface.y;
        points[corner] = m_Impl->ToWorld(onPath.v);
    }

    outPath = pathBuffer.AllocatePath(points.data(), static_cast<uint32>(points.size()));

    // Partial: the search did not reach the end polygon, or a buffer cut the path short of it.
    const bool isPartial = dtStatusDetail(findPathStatus, DT_PARTIAL_RESULT) ||
                           dtStatusDetail(findPathStatus, DT_BUFFER_TOO_SMALL) ||
                           dtStatusDetail(straightStatus, DT_BUFFER_TOO_SMALL);
    return isPartial ? PathStatus::Partial : PathStatus::Complete;
}

bool DetourNavMap::IsPointNavigable(const Mathematics::WorldPosition& point, float32 radius) const
{
    if (!IsBuilt())
        return false;

    const Mathematics::Vector3 pos = m_Impl->Chart.ToChart(point);
    const Mathematics::Vector3 extent(radius, radius * 2.0f, radius);

    dtPolyRef ref = 0;
    Mathematics::Vector3 nearestPos;
    dtStatus status = m_Impl->NavQuery->findNearestPoly(pos.v, extent.v, &m_Impl->Filter, &ref, nearestPos.v);
    if (dtStatusFailed(status) || ref == 0)
        return false;

    // Check XZ distance to nearest navigable point (height is checked separately
    // with a more generous tolerance since navmesh Y can differ from query Y due
    // to terrain slope within a polygon).
    const float32 dx = nearestPos.x - pos.x;
    const float32 dz = nearestPos.z - pos.z;
    const float32 distXZSq = dx * dx + dz * dz;
    const float32 dy = std::abs(nearestPos.y - pos.y);
    return distXZSq <= radius * radius && dy <= radius * 2.0f;
}

bool DetourNavMap::GetClosestNavigablePoint(const Mathematics::WorldPosition& point, float32 searchRadius,
                                             Mathematics::WorldPosition& outPoint) const
{
    if (!IsBuilt())
        return false;

    const Mathematics::Vector3 pos = m_Impl->Chart.ToChart(point);
    const Mathematics::Vector3 extent(searchRadius, searchRadius, searchRadius);

    dtPolyRef ref = 0;
    Mathematics::Vector3 nearestPos;
    dtStatus status = m_Impl->NavQuery->findNearestPoly(pos.v, extent.v, &m_Impl->Filter, &ref, nearestPos.v);
    if (dtStatusFailed(status) || ref == 0)
        return false;

    // Reject results outside the requested search radius in the XZ plane
    // (Detour's extent is an AABB, so corner results can exceed the radius).
    const float32 dx = nearestPos.x - pos.x;
    const float32 dz = nearestPos.z - pos.z;
    if (dx * dx + dz * dz > searchRadius * searchRadius)
        return false;

    outPoint = m_Impl->ToWorld(nearestPos.v);
    return true;
}

// NOTE: The start position is snapped to the nearest point on the navmesh via
// findNearestPoly before the raycast is performed. This means the actual ray
// origin may differ from `start` if the start is off-mesh.
// The returned hit point is along the snapped ray, not the original ray.
// Callers that need the exact ray origin should verify the start is on the
// navmesh (e.g., via IsPointNavigable) before calling Raycast.
bool DetourNavMap::Raycast(const Mathematics::WorldPosition& start, const Mathematics::WorldPosition& end,
                           Mathematics::WorldPosition& outHit) const
{
    if (!IsBuilt())
        return false;

    const Mathematics::Vector3 startPos = m_Impl->Chart.ToChart(start);
    const Mathematics::Vector3 endPos = m_Impl->Chart.ToChart(end);

    dtPolyRef startRef = 0;
    Mathematics::Vector3 nearestPos;
    dtStatus status = m_Impl->NavQuery->findNearestPoly(startPos.v, kPolySearchExtent.v,
                                                         &m_Impl->Filter, &startRef, nearestPos.v);
    if (dtStatusFailed(status) || startRef == 0)
        return false;

    float32 t = 0.0f;
    Mathematics::Vector3 hitNormal;
    dtPolyRef pathPolys[kMaxRaycastPolys];
    int32 pathPolyCount = 0;

    status = m_Impl->NavQuery->raycast(startRef, nearestPos.v, endPos.v, &m_Impl->Filter,
                                        &t, hitNormal.v, pathPolys, &pathPolyCount, kMaxRaycastPolys);
    if (dtStatusFailed(status))
        return false;

    if (t >= 1.0f)
        return false; // No hit, ray reached end

    const Mathematics::Vector3 hit = Mathematics::Lerp(nearestPos, endPos, t);
    outHit = m_Impl->ToWorld(hit.v);
    return true;
}

uint32 DetourNavMap::GetDebugVertexCount() const
{
    m_Impl->RefreshDebugMesh();
    return static_cast<uint32>(m_Impl->DebugVertices.size() / 3);
}

uint32 DetourNavMap::GetDebugTriangleCount() const
{
    m_Impl->RefreshDebugMesh();
    return static_cast<uint32>(m_Impl->DebugIndices.size() / 3);
}

const float32* DetourNavMap::GetDebugVertices() const
{
    m_Impl->RefreshDebugMesh();
    return m_Impl->DebugVertices.empty() ? nullptr : m_Impl->DebugVertices.data();
}

uint32 DetourNavMap::GetDebugBoundaryEdgeCount() const
{
    m_Impl->RefreshDebugMesh();
    return static_cast<uint32>(m_Impl->DebugBoundaryIndices.size() / 2);
}

const uint32* DetourNavMap::GetDebugBoundaryIndices() const
{
    m_Impl->RefreshDebugMesh();
    return m_Impl->DebugBoundaryIndices.empty() ? nullptr : m_Impl->DebugBoundaryIndices.data();
}

uint64 DetourNavMap::GetDebugMeshVersion() const
{
    m_Impl->RefreshDebugMesh();
    return m_Impl->DebugMeshVersion;
}

const uint32* DetourNavMap::GetDebugIndices() const
{
    m_Impl->RefreshDebugMesh();
    return m_Impl->DebugIndices.empty() ? nullptr : m_Impl->DebugIndices.data();
}

void* DetourNavMap::GetDetourNavMesh() const
{
    return m_Impl ? m_Impl->NavMesh : nullptr;
}

void* DetourNavMap::GetDetourNavMeshQuery() const
{
    return m_Impl ? m_Impl->NavQuery : nullptr;
}

#else // !GE_PATHFINDING_BACKEND_DETOUR

struct DetourNavMap::Impl
{
};

DetourNavMap::DetourNavMap()
    : m_Impl(std::make_unique<Impl>())
{
}

DetourNavMap::~DetourNavMap() = default;
DetourNavMap::DetourNavMap(DetourNavMap&&) noexcept = default;
DetourNavMap& DetourNavMap::operator=(DetourNavMap&&) noexcept = default;

bool DetourNavMap::Initialize(const NavMeshSettings& /*settings*/, const NavMeshChart& /*chart*/)
{
    return false;
}

bool DetourNavMap::IsBuilt() const
{
    return false;
}

const NavMeshSettings& DetourNavMap::GetSettings() const
{
    static const NavMeshSettings kNone;
    return kNone;
}

const NavMeshChart& DetourNavMap::GetChart() const
{
    static const NavMeshChart kNone;
    return kNone;
}

float32 DetourNavMap::GetTileSize(const NavMeshSettings& settings)
{
    return static_cast<float32>(kNavMeshTileCells) * settings.CellSize;
}

void DetourNavMap::GetTileBounds(const NavMeshSettings& settings, int32 tileX, int32 tileZ, float32& outMinX,
                                 float32& outMinZ, float32& outMaxX, float32& outMaxZ)
{
    const float32 tileSize = GetTileSize(settings);
    outMinX = static_cast<float32>(tileX) * tileSize;
    outMinZ = static_cast<float32>(tileZ) * tileSize;
    outMaxX = outMinX + tileSize;
    outMaxZ = outMinZ + tileSize;
}

float32 DetourNavMap::GetTileBorder(const NavMeshSettings& /*settings*/)
{
    return 0.0f;
}

float32 DetourNavMap::GetCellHeight(const NavMeshSettings& settings)
{
    return std::min(kMaxCellHeight, kCellHeightPerCellSize * settings.CellSize);
}

// No setting is at fault without the backend: refuse none, and let the bake fail where Initialize fails.
const char* DetourNavMap::RefuseSettings(const NavMeshSettings& /*settings*/)
{
    return nullptr;
}

bool DetourNavMap::BuildTile(const NavMeshSettings& /*settings*/, const NavTileKey& /*key*/,
                             const InputGeometry& /*geometry*/, NavMeshTileData& /*outTile*/, std::string& outError)
{
    outError = "the engine was built without the Recast/Detour backend";
    return false;
}

bool DetourNavMap::AddTile(const NavMeshTileData& /*tile*/, std::string* /*outRefusal*/)
{
    return false;
}

bool DetourNavMap::RemoveTile(const NavTileKey& /*key*/)
{
    return false;
}

uint32 DetourNavMap::GetTileCount() const
{
    return 0;
}

uint32 DetourNavMap::GetPolygonCount() const
{
    return 0;
}

uint64 DetourNavMap::GetTileDataBytes() const
{
    return 0;
}

void DetourNavMap::CopyTiles(std::vector<NavMeshTileData>& out) const
{
    out.clear();
}

PathStatus DetourNavMap::FindPath(const PathRequest& /*request*/, PathBuffer& /*pathBuffer*/, PathHandle& /*outPath*/) const
{
    return PathStatus::Failed;
}

bool DetourNavMap::IsPointNavigable(const Mathematics::WorldPosition& /*point*/, float32 /*radius*/) const
{
    return false;
}

bool DetourNavMap::GetClosestNavigablePoint(const Mathematics::WorldPosition& /*point*/, float32 /*searchRadius*/,
                                             Mathematics::WorldPosition& /*outPoint*/) const
{
    return false;
}

bool DetourNavMap::Raycast(const Mathematics::WorldPosition& /*start*/, const Mathematics::WorldPosition& /*end*/,
                           Mathematics::WorldPosition& /*outHit*/) const
{
    return false;
}

uint32 DetourNavMap::GetDebugVertexCount() const
{
    return 0;
}

uint32 DetourNavMap::GetDebugTriangleCount() const
{
    return 0;
}

const float32* DetourNavMap::GetDebugVertices() const
{
    return nullptr;
}

const uint32* DetourNavMap::GetDebugIndices() const
{
    return nullptr;
}

uint64 DetourNavMap::GetDebugMeshVersion() const
{
    return 0;
}

uint32 DetourNavMap::GetDebugBoundaryEdgeCount() const
{
    return 0;
}

const uint32* DetourNavMap::GetDebugBoundaryIndices() const
{
    return nullptr;
}

void* DetourNavMap::GetDetourNavMesh() const
{
    return nullptr;
}

void* DetourNavMap::GetDetourNavMeshQuery() const
{
    return nullptr;
}

#endif // GE_PATHFINDING_BACKEND_DETOUR

} // namespace GameEngine::Pathfinding
