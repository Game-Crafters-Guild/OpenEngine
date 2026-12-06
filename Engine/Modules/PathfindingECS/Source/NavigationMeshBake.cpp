#include "NavigationMeshBake.h"

#include "NavigationBackgroundJob.h"
#include "NavigationSourceCollector.h"

#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/VectorOps.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/NavSurfaceFile.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <exception>
#include <optional>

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

// The carves overlapping the rectangle as prisms; `points` holds their polygons. All chart-local.
void CarvePrisms(const std::vector<NavigationCarve>& carves, float32 minX, float32 minZ, float32 maxX, float32 maxZ,
                 std::vector<float32>& points, std::vector<Pathfinding::DetourNavMap::CarvePrism>& prisms)
{
    constexpr float32 kTwoPi = 2.0f * Mathematics::Pi;
    const float32 circumscribe = 1.0f / std::cos(kTwoPi / (2.0f * static_cast<float32>(kCarveSides)));
    std::vector<size_t> firsts;
    for (const NavigationCarve& carve : carves)
    {
        if (!carve.OverlapsXZ(minX, minZ, maxX, maxZ))
            continue;
        firsts.push_back(points.size());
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
    // The pointers are set once every polygon is in: growing the array would move them.
    for (size_t prism = 0; prism < prisms.size(); ++prism)
        prisms[prism].Points = points.data() + firsts[prism];
}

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
        ReadTileRectangle(job.Settings, job.Key, minX, minZ, maxX, maxZ);
        const uint64 contentHash =
            NavigationTileContentHash(job.Input, *job.Geometry, *job.Carves, minX, minZ, maxX, maxZ);
        if (job.BakedTile)
        {
            // The baked bytes serve as they are, under the hash they were baked with.
            job.Tile.Key = job.Key;
            job.Tile.Data = job.BakedTile->Data;
            job.Tile.PolygonCount = job.BakedTile->PolygonCount;
            job.Tile.ContentHash = job.BakedTile->ContentHash;
            job.Stale = job.BakedTile->ContentHash != contentHash;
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
            std::vector<float32> carvePoints;
            std::vector<Pathfinding::DetourNavMap::CarvePrism> carves;
            CarvePrisms(*job.Carves, minX, minZ, maxX, maxZ, carvePoints, carves);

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
    CallBakeGeometryHookForTests();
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
        ReadTileRectangle(m_Settings, job->Key, minX, minZ, maxX, maxZ);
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
