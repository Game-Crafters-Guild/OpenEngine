#include "NavigationMeshBake.h"

#include "NavigationBackgroundJob.h"
#include "NavigationSourceCollector.h"

#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/VectorOps.h"
#include "Memory/ScratchScope.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/NavSurfaceFile.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <exception>
#include <limits>
#include <optional>
#include <span>

namespace GameEngine::PathfindingECS
{

struct NavigationMeshBake::TileJob
{
    Pathfinding::NavMeshSettings Settings;
    Pathfinding::NavTileKey Key;
    // The tile's terrain lattice in the chart's frame, snapshotted on the main thread; the job adds
    // the static geometry, which is in the same frame.
    NavigationTriangles Input;
    std::shared_ptr<const NavigationStaticGeometry> Geometry;
    std::shared_ptr<const std::vector<NavigationCarve>> Carves;
    // The baked tile to load instead of building one, and the data that owns it; null to build.
    const Pathfinding::NavSurfaceTile* BakedTile = nullptr;
    std::shared_ptr<const Pathfinding::NavSurfaceData> BakedData;
    // The content hash the mesh's current tile was built with, when unchanged content is left out.
    std::optional<uint64> CurrentHash;

    // Written by the job before Finished is released; read by the main thread after acquiring it.
    Pathfinding::NavMeshTileData Tile;
    std::string Error;
    bool Succeeded = false;
    bool Stale = false;
    // The content equals the current tile's: nothing was built and nothing is applied.
    bool Unchanged = false;
    std::atomic<bool> Finished{false};
};

namespace
{

namespace MeshBake
{

// The chart-local XZ rectangle a tile's build reads: the tile's rectangle widened by the border.
void ReadTileRectangle(const Pathfinding::NavMeshSettings& settings, const Pathfinding::NavTileKey& key, float32& minX,
                       float32& minZ, float32& maxX, float32& maxZ)
{
    Pathfinding::DetourNavMap::GetTileBounds(settings, key.X, key.Z, minX, minZ, maxX, maxZ);
    const float32 border = Pathfinding::DetourNavMap::GetTileBorder(settings);
    minX -= border;
    minZ -= border;
    maxX += border;
    maxZ += border;
}

// Sides of the polygon a carve's cylinder is cut as. The polygon circumscribes the circle, so the cut
// covers the whole cylinder.
constexpr uint32 kCarveSides = 12;
constexpr float32 kMinCarvePolygonDoubledArea = 2.0e-8f;
constexpr float32 kVerticalPrismFaceTolerance = 1.0e-4f;
constexpr float64 kVerticalNormalYRatioSquared = 1.0e-8;

// Appends obstacle carves overlapping the rectangle as prisms; callers resolve Points once all carves are in.
void AppendObstacleCarves(const std::vector<NavigationCarve>& carves, float32 minX, float32 minZ, float32 maxX,
                          float32 maxZ, std::vector<float32>& points, std::vector<size_t>& pointOffsets,
                          std::vector<Pathfinding::DetourNavMap::CarvePrism>& prisms)
{
    constexpr float32 kTwoPi = 2.0f * Mathematics::Pi;
    const float32 circumscribe = 1.0f / std::cos(kTwoPi / (2.0f * static_cast<float32>(kCarveSides)));
    for (const NavigationCarve& carve : carves)
    {
        if (!carve.OverlapsXZ(minX, minZ, maxX, maxZ))
            continue;
        pointOffsets.push_back(points.size());
        const float32 radius = carve.Radius * circumscribe;
        const Mathematics::Vector3 center(carve.X, carve.MinY, carve.Z);
        for (uint32 side = 0; side < kCarveSides; ++side)
        {
            const float32 angle = kTwoPi * static_cast<float32>(side) / static_cast<float32>(kCarveSides);
            const Mathematics::Vector3 local =
                center + Mathematics::Vector3(radius * std::cos(angle), 0.0f, radius * std::sin(angle));
            points.insert(points.end(), local.v, local.v + 3);
        }
        Pathfinding::DetourNavMap::CarvePrism& prism = prisms.emplace_back();
        prism.PointCount = kCarveSides;
        prism.MinY = carve.MinY;
        prism.MaxY = carve.MaxY;
    }
}

Mathematics::Vector3 VertexAt(const NavigationTriangles& triangles, uint32 vertexIndex)
{
    const size_t base = static_cast<size_t>(vertexIndex) * 3;
    return {triangles.Vertices[base], triangles.Vertices[base + 1], triangles.Vertices[base + 2]};
}

// Returns the finite, non-degenerate XZ convex hull of `points`, or empty when fewer than 3 vertices or tiny area.
std::vector<Mathematics::Vector2> CarvePolygonHull(std::vector<Mathematics::Vector2>& points)
{
    points.erase(std::remove_if(points.begin(), points.end(),
                                [](const Mathematics::Vector2& point) {
                                    return !std::isfinite(point.x) || !std::isfinite(point.y);
                                }),
                 points.end());
    if (points.size() < 3)
        return {};
    std::vector<Mathematics::Vector2> hull = Mathematics::ConvexHull(points);
    if (hull.size() < 3 || !(std::abs(Mathematics::PolygonDoubledSignedArea(hull)) > kMinCarvePolygonDoubledArea))
        return {};
    return hull;
}

// True when every triangle lies on yMin, on yMax, or in a vertical plane (excludes pitch, roll and shear).
bool IsVerticalPrism(const NavigationTriangles& triangles, const NavigationStaticGeometry::Item& item)
{
    if (item.IndexCount < 3)
        return false;
    const float32 yMin = item.Bounds.min.y;
    const float32 yMax = item.Bounds.max.y;
    const float32 yTolerance = kVerticalPrismFaceTolerance * std::max(1.0f, yMax - yMin);

    for (uint32 offset = 0; offset + 2 < item.IndexCount; offset += 3)
    {
        const Mathematics::Vector3 a = VertexAt(triangles, triangles.Indices[item.FirstIndex + offset]);
        const Mathematics::Vector3 b = VertexAt(triangles, triangles.Indices[item.FirstIndex + offset + 1]);
        const Mathematics::Vector3 c = VertexAt(triangles, triangles.Indices[item.FirstIndex + offset + 2]);
        const bool onBottom = std::abs(a.y - yMin) <= yTolerance && std::abs(b.y - yMin) <= yTolerance &&
                              std::abs(c.y - yMin) <= yTolerance;
        if (onBottom)
            continue;
        const bool onTop = std::abs(a.y - yMax) <= yTolerance && std::abs(b.y - yMax) <= yTolerance &&
                           std::abs(c.y - yMax) <= yTolerance;
        if (onTop)
            continue;

        const float64 e1x = static_cast<float64>(b.x) - static_cast<float64>(a.x);
        const float64 e1y = static_cast<float64>(b.y) - static_cast<float64>(a.y);
        const float64 e1z = static_cast<float64>(b.z) - static_cast<float64>(a.z);
        const float64 e2x = static_cast<float64>(c.x) - static_cast<float64>(a.x);
        const float64 e2y = static_cast<float64>(c.y) - static_cast<float64>(a.y);
        const float64 e2z = static_cast<float64>(c.z) - static_cast<float64>(a.z);
        const float64 nx = e1y * e2z - e1z * e2y;
        const float64 ny = e1z * e2x - e1x * e2z;
        const float64 nz = e1x * e2y - e1y * e2x;
        const float64 lenSq = nx * nx + ny * ny + nz * nz;
        if (!(lenSq > 0.0) || ny * ny > kVerticalNormalYRatioSquared * lenSq)
            return false;
    }
    return true;
}

void AddEdgeIntersectionWithY(const Mathematics::Vector3& a, const Mathematics::Vector3& b, float32 ySample,
                              std::vector<Mathematics::Vector2>& outPoints)
{
    if (a.y == ySample)
        outPoints.push_back(Mathematics::GroundPoint(a));
    if ((a.y < ySample) != (b.y < ySample) && a.y != ySample && b.y != ySample)
    {
        const Mathematics::Vector3& low = a.y < b.y ? a : b;
        const Mathematics::Vector3& high = a.y < b.y ? b : a;
        const float64 denom = static_cast<float64>(high.y) - static_cast<float64>(low.y);
        if (!(denom > 0.0))
            return;
        const float32 t = static_cast<float32>((static_cast<float64>(ySample) - static_cast<float64>(low.y)) / denom);
        outPoints.push_back(Mathematics::Lerp(Mathematics::GroundPoint(low), Mathematics::GroundPoint(high), t));
    }
}

// Intersects every triangle edge of `item` with horizontal plane Y = ySample, storing XZ points in Vector2(x, z).
void SliceItemAtY(const NavigationTriangles& triangles, const NavigationStaticGeometry::Item& item, float32 ySample,
                  std::vector<Mathematics::Vector2>& outPoints)
{
    outPoints.clear();
    for (uint32 offset = 0; offset + 2 < item.IndexCount; offset += 3)
    {
        const Mathematics::Vector3 a = VertexAt(triangles, triangles.Indices[item.FirstIndex + offset]);
        const Mathematics::Vector3 b = VertexAt(triangles, triangles.Indices[item.FirstIndex + offset + 1]);
        const Mathematics::Vector3 c = VertexAt(triangles, triangles.Indices[item.FirstIndex + offset + 2]);
        AddEdgeIntersectionWithY(a, b, ySample, outPoints);
        AddEdgeIntersectionWithY(b, c, ySample, outPoints);
        AddEdgeIntersectionWithY(c, a, ySample, outPoints);
    }
}

void AppendCarvePolygon(const std::vector<Mathematics::Vector2>& hull, float32 slabMinY, float32 slabMaxY,
                        float32 tileMinX, float32 tileMinZ, float32 tileMaxX, float32 tileMaxZ,
                        std::vector<float32>& points, std::vector<size_t>& pointOffsets,
                        std::vector<Pathfinding::DetourNavMap::CarvePrism>& prisms)
{
    if (hull.size() < 3)
        return;
    float32 polyMinX = hull[0].x;
    float32 polyMaxX = hull[0].x;
    float32 polyMinZ = hull[0].y;
    float32 polyMaxZ = hull[0].y;
    for (size_t i = 1; i < hull.size(); ++i)
    {
        polyMinX = std::min(polyMinX, hull[i].x);
        polyMaxX = std::max(polyMaxX, hull[i].x);
        polyMinZ = std::min(polyMinZ, hull[i].y);
        polyMaxZ = std::max(polyMaxZ, hull[i].y);
    }
    if (polyMaxX < tileMinX || polyMinX > tileMaxX || polyMaxZ < tileMinZ || polyMinZ > tileMaxZ)
        return;

    pointOffsets.push_back(points.size());
    for (const Mathematics::Vector2& vertex : hull)
        points.insert(points.end(), {vertex.x, slabMinY, vertex.y});
    Pathfinding::DetourNavMap::CarvePrism& prism = prisms.emplace_back();
    prism.PointCount = static_cast<uint32>(hull.size());
    prism.MinY = slabMinY;
    prism.MaxY = slabMaxY;
}

// Appends interior carves for solid static colliders tall enough to trap walkable headroom under their top face.
// Vertical prisms emit one prism; tilted or round convex colliders emit horizontal slabs sampled above each slab.
void AppendSolidColliderCarves(const Pathfinding::NavMeshSettings& settings, const NavigationStaticGeometry& geometry,
                               float32 minX, float32 minZ, float32 maxX, float32 maxZ, float32 tileMinY,
                               std::vector<float32>& points, std::vector<size_t>& pointOffsets,
                               std::vector<Pathfinding::DetourNavMap::CarvePrism>& prisms)
{
    if (!geometry.HasSolidVolumes)
        return;
    if (!(settings.CellSize > 0.0f && std::isfinite(settings.CellSize)) ||
        !(settings.AgentHeight >= 0.0f && std::isfinite(settings.AgentHeight)) || !std::isfinite(tileMinY))
        return;

    const float32 ch = Pathfinding::DetourNavMap::GetCellHeight(settings);
    int32 walkableHeight = 0;
    if (!Math::TryCeilToInteger(settings.AgentHeight / ch, walkableHeight))
        return;

    // A slab's hull is the cross-section margin above the slab's top. A span cut there has at most
    // (walkableHeight - 1.5) cells of headroom under the collider, so no walkable span is cut. A span with
    // walkableHeight cells of headroom inside the collider is always cut.
    float32 margin = 0.0f;
    float32 topInset = 0.0f;
    float32 slabThickness = 0.0f;
    if (walkableHeight >= 3)
    {
        margin = ch;
        topInset = static_cast<float32>(walkableHeight - 1) * ch;
        slabThickness = (static_cast<float32>(walkableHeight) - 2.5f) * ch;
    }
    else if (walkableHeight == 2)
    {
        margin = 0.5f * ch;
        topInset = ch;
        slabThickness = 0.25f * ch;
    }
    else
    {
        margin = 0.5f * ch;
        topInset = 0.5f * ch;
        slabThickness = 0.0f;
    }

    Memory::ScratchScope scratch;
    const std::span<const uint32> solidItems = geometry.CollectOverlappingSolidItems(minX, minZ, maxX, maxZ, scratch);
    if (solidItems.empty())
        return;

    const float32 maxSpanY = tileMinY + static_cast<float32>(Pathfinding::DetourNavMap::kMaxSpanCells) * ch;
    std::vector<Mathematics::Vector2> slicePoints;

    for (const uint32 itemIndex : solidItems)
    {
        const NavigationStaticGeometry::Item& item = geometry.Items[itemIndex];
        if (item.Bounds.IsEmpty() || item.IndexCount < 3)
            continue;
        const float32 yMin = item.Bounds.min.y;
        const float32 yMax = item.Bounds.max.y;
        if (!std::isfinite(yMin) || !std::isfinite(yMax))
            continue;

        const float32 loopEndY = std::min(yMax - topInset, maxSpanY);
        if (loopEndY < yMin)
            continue;

        if (IsVerticalPrism(geometry.Triangles, item))
        {
            slicePoints.clear();
            for (uint32 offset = 0; offset < item.IndexCount; ++offset)
            {
                const Mathematics::Vector3 vertex =
                    VertexAt(geometry.Triangles, geometry.Triangles.Indices[item.FirstIndex + offset]);
                slicePoints.push_back(Mathematics::GroundPoint(vertex));
            }
            AppendCarvePolygon(CarvePolygonHull(slicePoints), yMin, std::min(yMax - margin, maxSpanY), minX, minZ, maxX,
                               maxZ, points, pointOffsets, prisms);
            continue;
        }

        float32 slabMinY = yMin;
        for (;;)
        {
            const float32 slabMaxY = std::min(slabMinY + slabThickness, loopEndY);
            const float32 ySample = slabMaxY + margin;
            SliceItemAtY(geometry.Triangles, item, ySample, slicePoints);
            AppendCarvePolygon(CarvePolygonHull(slicePoints), slabMinY, slabMaxY, minX, minZ, maxX, maxZ, points,
                               pointOffsets, prisms);
            if (slabMaxY >= loopEndY)
                break;
            const float32 nextMinY = slabThickness > 0.0f ? slabMaxY : std::min(slabMinY + 0.5f * ch, loopEndY);
            if (!(nextMinY > slabMinY))
                break;
            slabMinY = nextMinY;
        }
    }
}

} // namespace MeshBake

} // namespace

uint64 NavigationTileContentHash(const NavigationTriangles& lattice, const NavigationStaticGeometry& geometry,
                                 const std::vector<NavigationCarve>& carves, float32 minX, float32 minZ, float32 maxX,
                                 float32 maxZ)
{
    using Hashing::Fnv1a64;
    uint64 hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, Pathfinding::kNavSurfaceFormatVersion);
    hash = Fnv1a64(lattice.Vertices.data(), lattice.Vertices.size() * sizeof(float32), hash);
    hash = Fnv1a64(lattice.Indices.data(), lattice.Indices.size() * sizeof(uint32), hash);
    hash = Hashing::Fnv1a64Value(hash, geometry.HashOverlapping(minX, minZ, maxX, maxZ));
    std::vector<uint64> carveHashes;
    for (const NavigationCarve& carve : carves)
        if (carve.OverlapsXZ(minX, minZ, maxX, maxZ))
            carveHashes.push_back(Fnv1a64(&carve, sizeof(carve)));
    std::sort(carveHashes.begin(), carveHashes.end());
    return Fnv1a64(carveHashes.data(), carveHashes.size() * sizeof(uint64), hash);
}

void NavigationMeshBake::RunTileJob(TileJob& job)
{
    try
    {
        float32 minX = 0.0f, minZ = 0.0f, maxX = 0.0f, maxZ = 0.0f;
        MeshBake::ReadTileRectangle(job.Settings, job.Key, minX, minZ, maxX, maxZ);
        const uint64 contentHash =
            NavigationTileContentHash(job.Input, *job.Geometry, *job.Carves, minX, minZ, maxX, maxZ);
        if (job.BakedTile)
        {
            job.Stale = job.BakedTile->ContentHash != contentHash;
            // A baked tile that the mesh holds already stays in place, so the paths over it hold.
            job.Unchanged = job.CurrentHash == job.BakedTile->ContentHash;
            if (!job.Unchanged)
            {
                // The baked bytes serve as they are, under the hash they were baked with.
                job.Tile.Key = job.Key;
                job.Tile.Data = job.BakedTile->Data;
                job.Tile.PolygonCount = job.BakedTile->PolygonCount;
                job.Tile.ContentHash = job.BakedTile->ContentHash;
            }
            job.Succeeded = true;
        }
        else if (job.CurrentHash == contentHash)
        {
            job.Unchanged = true;
            job.Succeeded = true;
        }
        else
        {
            job.Geometry->AppendOverlapping(minX, minZ, maxX, maxZ, job.Input);
            // The input can include whole meshes across many tiles. Keep the erosion border and
            // one more cell for rounding between the chart bounds and the ground sampling grid.
            const float32 cell = job.Settings.CellSize;
            job.Input.CullOutsideXZ(minX - cell, minZ - cell, maxX + cell, maxZ + cell);
            std::vector<float32> carvePoints;
            std::vector<size_t> carvePointOffsets;
            std::vector<Pathfinding::DetourNavMap::CarvePrism> carves;
            if (job.Input.TriangleCount() > 0)
            {
                float32 tileMinY = std::numeric_limits<float32>::infinity();
                for (size_t yIndex = 1; yIndex < job.Input.Vertices.size(); yIndex += 3)
                    tileMinY = std::min(tileMinY, job.Input.Vertices[yIndex]);
                MeshBake::AppendObstacleCarves(*job.Carves, minX, minZ, maxX, maxZ, carvePoints, carvePointOffsets,
                                               carves);
                MeshBake::AppendSolidColliderCarves(job.Settings, *job.Geometry, minX, minZ, maxX, maxZ, tileMinY,
                                                    carvePoints, carvePointOffsets, carves);
                // The pointers are set once every polygon is in: growing the array would move them.
                for (size_t prism = 0; prism < carves.size(); ++prism)
                    carves[prism].Points = carvePoints.data() + carvePointOffsets[prism];
            }

            Pathfinding::DetourNavMap::InputGeometry input;
            input.Vertices = job.Input.Vertices.data();
            input.VertexCount = job.Input.VertexCount();
            input.Indices = job.Input.Indices.data();
            input.TriangleCount = job.Input.TriangleCount();
            input.Carves = carves.data();
            input.CarveCount = static_cast<uint32>(carves.size());
            job.Succeeded = Pathfinding::DetourNavMap::BuildTile(job.Settings, job.Key, input, job.Tile, job.Error);
            job.Tile.ContentHash = contentHash;
        }
    }
    catch (const std::exception& e)
    {
        job.Succeeded = false;
        job.Error = e.what();
    }
    job.Input = {};
    job.Finished.store(true, std::memory_order_release);
}

NavigationMeshBake::NavigationMeshBake(const Pathfinding::NavMeshSettings& settings,
                                       const Pathfinding::NavMeshChart& chart, std::vector<Pathfinding::NavTileKey> tiles,
                                       std::shared_ptr<const NavigationStaticGeometry> geometry,
                                       std::shared_ptr<const std::vector<NavigationCarve>> carves, uint32 terrainStride)
    : m_Settings(settings), m_Chart(chart), m_Tiles(std::move(tiles)), m_Geometry(std::move(geometry)),
      m_Carves(std::move(carves)), m_TerrainStride(terrainStride)
{
    // A bake whose geometry job builds the geometry starts with none; the job builds it in the chart's frame.
    assert((!m_Geometry || m_Geometry->Origin == m_Chart.Origin) &&
           "NavigationMeshBake: the geometry is not in the chart's frame");
}

// The geometry job's input: the sources, the chart's origin, the frame the geometry is built in, and the
// bounds an item must touch when the update could not check it.
struct NavigationMeshGeometryInput
{
    NavigationGeometrySources Sources;
    Mathematics::WorldPosition Origin;
    std::optional<NavigationBounds> RequiredInside;
};

// The geometry job's build: the static geometry in the chart's frame, shared by the tiles once built; null when
// no item touches RequiredInside.
static std::shared_ptr<const NavigationStaticGeometry> BuildSharedStaticGeometry(
    NavigationMeshGeometryInput input, JobSystem::WorkStealingThreadPool* pool, const std::atomic<bool>& cancelled)
{
    CallBakeHookForTests(BakeHookPoint::GeometryBuild);
    auto geometry = std::make_shared<const NavigationStaticGeometry>(
        BuildNavigationStaticGeometry(input.Sources, input.Origin, pool, &cancelled));
    if (input.RequiredInside && !geometry->HasItemInside(*input.RequiredInside))
        return nullptr;
    return geometry;
}

NavigationMeshBake::NavigationMeshBake(const Pathfinding::NavMeshSettings& settings,
                                       const Pathfinding::NavMeshChart& chart, std::vector<Pathfinding::NavTileKey> tiles,
                                       NavigationGeometrySources sources, std::optional<NavigationBounds> requiredInside,
                                       JobSystem::WorkStealingThreadPool* pool,
                                       std::shared_ptr<const std::vector<NavigationCarve>> carves, uint32 terrainStride)
    : NavigationMeshBake(settings, chart, std::move(tiles), nullptr, std::move(carves), terrainStride)
{
    // A bake is bulk work: the build runs on the Background lane, as its tiles do.
    m_GeometryJob = std::make_unique<GeometryJob>(
        NavigationMeshGeometryInput{std::move(sources), chart.Origin, std::move(requiredInside)}, pool,
        BuildSharedStaticGeometry);
}

NavigationMeshBake::~NavigationMeshBake() = default;

bool NavigationMeshBake::TakeGeometry()
{
    if (m_Geometry || !m_GeometryJob)
        return true;
    if (!m_GeometryJob->IsFinished())
        return false;
    m_Geometry = m_GeometryJob->Take();
    m_GeometryJob.reset();
    return true;
}

void NavigationMeshBake::SkipUnchangedTiles(const Pathfinding::DetourNavMap& mesh)
{
    std::vector<Pathfinding::NavMeshTileData> tiles;
    mesh.CopyTiles(tiles);
    // In key order the map fills at its end; a stable sort keeps the last tile of a key the one that stays.
    std::stable_sort(tiles.begin(), tiles.end(),
                     [](const Pathfinding::NavMeshTileData& a, const Pathfinding::NavMeshTileData& b) {
                         return Pathfinding::NavTileKeyLess{}(a.Key, b.Key);
                     });
    for (const Pathfinding::NavMeshTileData& tile : tiles)
        m_CurrentHashes.InsertOrAssign(tile.Key, tile.ContentHash);
}

void NavigationMeshBake::UseBakedTiles(std::shared_ptr<const Pathfinding::NavSurfaceData> data)
{
    m_BakedTiles.Clear();
    m_BakedData = std::move(data);
    if (!m_BakedData || m_BakedData->Profiles.empty() || m_BakedData->Profiles[0].Charts.empty())
        return;
    // In key order the map fills at its end; a stable sort keeps the last tile of a key the one that stays.
    using KeyedTile = std::pair<Pathfinding::NavTileKey, const Pathfinding::NavSurfaceTile*>;
    std::vector<KeyedTile> tiles;
    for (const Pathfinding::NavSurfaceTile& tile : m_BakedData->Profiles[0].Charts[0].Tiles)
        tiles.push_back({{m_Chart.Id, tile.X, tile.Z}, &tile});
    std::stable_sort(tiles.begin(), tiles.end(), [](const KeyedTile& a, const KeyedTile& b) {
        return Pathfinding::NavTileKeyLess{}(a.first, b.first);
    });
    for (const KeyedTile& tile : tiles)
        m_BakedTiles.InsertOrAssign(tile.first, tile.second);
}

bool NavigationMeshBake::SubmitTiles(const NavigationTerrainSource& terrain, JobSystem::WorkStealingThreadPool* pool,
                                     uint32 maxTiles, Mathematics::WorldPosition& outWaitPoint)
{
    for (uint32 submitted = 0; submitted < maxTiles && m_NextTile < GetTileCount(); ++submitted)
    {
        auto job = std::make_shared<TileJob>();
        job->Settings = m_Settings;
        job->Key = m_Tiles[m_NextTile];
        job->Geometry = m_Geometry;
        job->Carves = m_Carves;
        if (const Pathfinding::NavSurfaceTile* const* baked = m_BakedTiles.Find(job->Key))
        {
            job->BakedTile = *baked;
            job->BakedData = m_BakedData;
        }
        if (const uint64* current = m_CurrentHashes.Find(job->Key))
            job->CurrentHash = *current;

        float32 minX = 0.0f, minZ = 0.0f, maxX = 0.0f, maxZ = 0.0f;
        MeshBake::ReadTileRectangle(m_Settings, job->Key, minX, minZ, maxX, maxZ);
        if (!AppendTerrainLattice(terrain, m_Chart.Origin, minX, minZ, maxX, maxZ, m_TerrainStride, job->Input,
                                  outWaitPoint))
            return false;

        ++m_NextTile;
        m_InFlight.push_back(job);
        // A bake is bulk work: its tiles run on the Background lane, after the frame's and a load's Normal work.
        if (pool)
            pool->Submit([job]() { RunTileJob(*job); }, JobSystem::JobPriority::Background);
        else
            RunTileJob(*job);
    }
    return true;
}

bool NavigationMeshBake::ApplyFinishedTiles(Pathfinding::DetourNavMap& map,
                                            std::vector<Pathfinding::NavTileKey>& outApplied,
                                            Pathfinding::NavTileKey& outFailed, std::string& outError)
{
    bool allApplied = true;
    for (size_t i = 0; i < m_InFlight.size();)
    {
        TileJob& job = *m_InFlight[i];
        if (!job.Finished.load(std::memory_order_acquire))
        {
            ++i;
            continue;
        }
        std::string refusal;
        if (job.Succeeded && !job.Unchanged && !map.AddTile(job.Tile, &refusal))
        {
            if (job.BakedTile)
            {
                // Baked bytes the mesh refuses are stale: the tile rebakes from the ground.
                job.Stale = true;
            }
            else
            {
                job.Succeeded = false;
                job.Error = "Detour refused the tile: " + refusal;
            }
        }
        else if (job.Succeeded && !job.Unchanged)
        {
            outApplied.push_back(job.Key);
            if (!job.BakedTile)
                ++m_BuiltTiles;
        }
        if (!job.Succeeded && allApplied)
        {
            // The first failure is reported; the other finished tiles still go in.
            outFailed = job.Key;
            outError = job.Error;
            allApplied = false;
        }
        ++m_FinishedTiles;
        if (job.Stale)
            m_StaleTiles.push_back(job.Key);
        if (job.Unchanged && !job.BakedTile)
            m_UnchangedTiles.push_back(job.Key);
        m_InFlight[i] = std::move(m_InFlight.back());
        m_InFlight.pop_back();
    }
    return allApplied;
}

bool NavigationMeshBake::IsComplete() const
{
    return m_NextTile == GetTileCount() && m_InFlight.empty();
}

} // namespace GameEngine::PathfindingECS
