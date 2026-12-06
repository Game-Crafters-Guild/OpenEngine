#include "Pathfinding/GridMap.h"
#include "AStarSolver.h"
#include "GridRegions.h"
#include "HexGridHelpers.h"
#include "Logger/Logger.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector2.h"
#include "PathSmoother.h"
#include "Pathfinding/PathBuffer.h"
#include "Types/GeometricReserve.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <numbers>
#include <queue>

namespace GameEngine::Pathfinding
{

namespace
{

// One path-solve window on one map for the scope; closed on every exit, a
// solve that throws included.
class ScopedPathSolveWindow
{
public:
    explicit ScopedPathSolveWindow(const GridMap& map)
        : m_Map(map)
    {
        m_Map.OpenPathSolveWindow();
    }

    ~ScopedPathSolveWindow()
    {
        m_Map.ClosePathSolveWindow();
    }

    ScopedPathSolveWindow(const ScopedPathSolveWindow&) = delete;
    ScopedPathSolveWindow& operator=(const ScopedPathSolveWindow&) = delete;

private:
    const GridMap& m_Map;
};

// An axis-aligned rectangle in the XZ plane, in world metres.
struct CellRectangle
{
    float32 MinX = 0.0f, MinZ = 0.0f, MaxX = 0.0f, MaxZ = 0.0f;
};

float32 PointRectangleDistanceSq(float32 x, float32 z, const CellRectangle& rectangle)
{
    const float32 dx = std::max({rectangle.MinX - x, 0.0f, x - rectangle.MaxX});
    const float32 dz = std::max({rectangle.MinZ - z, 0.0f, z - rectangle.MaxZ});
    return dx * dx + dz * dz;
}

float32 PointSegmentDistanceSq(float32 x, float32 z, float32 ax, float32 az, float32 bx, float32 bz)
{
    const float32 dx = bx - ax, dz = bz - az;
    const float32 lengthSq = dx * dx + dz * dz;
    const float32 t = lengthSq > 0.0f ? Math::Clamp01(((x - ax) * dx + (z - az) * dz) / lengthSq) : 0.0f;
    const float32 ex = ax + dx * t - x, ez = az + dz * t - z;
    return ex * ex + ez * ez;
}

// True when the segment from a to b has a point inside the rectangle or on its border.
bool SegmentTouchesRectangle(float32 ax, float32 az, float32 bx, float32 bz, const CellRectangle& rectangle)
{
    float32 enter = 0.0f, leave = 1.0f;
    const Mathematics::Vector2 delta(bx - ax, bz - az);
    const Mathematics::Vector2 start(ax, az);
    const Mathematics::Vector2 low(rectangle.MinX, rectangle.MinZ);
    const Mathematics::Vector2 high(rectangle.MaxX, rectangle.MaxZ);
    for (uint32 axis = 0; axis < 2; ++axis)
    {
        if (delta[axis] == 0.0f)
        {
            if (start[axis] < low[axis] || start[axis] > high[axis])
                return false;
            continue;
        }
        float32 t0 = (low[axis] - start[axis]) / delta[axis];
        float32 t1 = (high[axis] - start[axis]) / delta[axis];
        if (t0 > t1)
            std::swap(t0, t1);
        enter = std::max(enter, t0);
        leave = std::min(leave, t1);
        if (enter > leave)
            return false;
    }
    return true;
}

// The squared distance between the segment from a to b and the rectangle: zero when they touch,
// otherwise the nearest of the segment's ends to the rectangle and the rectangle's corners to the
// segment.
float32 SegmentRectangleDistanceSq(float32 ax, float32 az, float32 bx, float32 bz, const CellRectangle& rectangle)
{
    if (SegmentTouchesRectangle(ax, az, bx, bz, rectangle))
        return 0.0f;
    return std::min({PointRectangleDistanceSq(ax, az, rectangle), PointRectangleDistanceSq(bx, bz, rectangle),
                     PointSegmentDistanceSq(rectangle.MinX, rectangle.MinZ, ax, az, bx, bz),
                     PointSegmentDistanceSq(rectangle.MaxX, rectangle.MinZ, ax, az, bx, bz),
                     PointSegmentDistanceSq(rectangle.MinX, rectangle.MaxZ, ax, az, bx, bz),
                     PointSegmentDistanceSq(rectangle.MaxX, rectangle.MaxZ, ax, az, bx, bz)});
}

// The footprint of `radius` in cells: none within half a cell or for NaN. Width + Depth cells reach past every
// edge, so a larger radius, or one that no cell count holds, takes that count and no cell is clear for it.
uint32 FootprintCells(const GridSettings& settings, float32 radius)
{
    if (!(radius > settings.CellSize * 0.5f))
        return 0;
    const uint32 pastEveryEdge = settings.Width + settings.Depth;
    uint32 cells = 0;
    if (!Math::TryCeilToInteger(radius / settings.CellSize, cells))
        return pastEveryEdge;
    return std::min(cells, pastEveryEdge);
}

} // namespace

GridMap::ReadView::ReadView(const GridMap& map)
    : m_Settings(map.m_Settings)
    , m_Costs(map.m_Costs.data())
    , m_Heights(map.m_Heights.data())
    , m_Blocked(map.m_Blocked.data())
    , m_DynamicBlocked(map.m_DynamicBlocked.data())
    , m_Reservations(map.m_Reservations.data())
{
}

void GridMap::ReadView::GetNeighbors(uint32 cellIndex, uint32* outNeighbors, float32* outBaseCosts, uint32& outCount) const
{
    outCount = 0;
    uint32 cx = 0, cz = 0;
    CellFromIndex(cellIndex, cx, cz);

    if (m_Settings.Type == GridType::Square)
    {
        // Cardinals first (indices 0-3), then diagonals (indices 4-7).
        static constexpr float32 kDiagonalCost = std::numbers::sqrt2_v<float32>;
        static constexpr int32 dx[] = {0, 0, 1, -1, 1, -1, 1, -1};
        static constexpr int32 dz[] = {-1, 1, 0, 0, -1, -1, 1, 1};
        static constexpr float32 costs[] = {1.0f, 1.0f, 1.0f, 1.0f, kDiagonalCost, kDiagonalCost, kDiagonalCost, kDiagonalCost};
        // For each diagonal, the two cardinal neighbors that must be walkable
        // to prevent corner-cutting through blocked cells.
        // Diagonal (1,-1) needs (1,0)[idx 2] and (0,-1)[idx 0]
        // Diagonal (-1,-1) needs (-1,0)[idx 3] and (0,-1)[idx 0]
        // Diagonal (1,1) needs (1,0)[idx 2] and (0,1)[idx 1]
        // Diagonal (-1,1) needs (-1,0)[idx 3] and (0,1)[idx 1]
        static constexpr uint32 diagCardinalA[] = {2, 3, 2, 3};
        static constexpr uint32 diagCardinalB[] = {0, 0, 1, 1};

        // Track which cardinal directions are walkable for the corner-cut check.
        bool cardinalWalkable[4] = {false, false, false, false};

        // Add cardinal neighbors (always eligible)
        for (uint32 i = 0; i < 4; ++i)
        {
            const int32 nx = static_cast<int32>(cx) + dx[i];
            const int32 nz = static_cast<int32>(cz) + dz[i];
            if (nx >= 0 && nx < static_cast<int32>(m_Settings.Width) &&
                nz >= 0 && nz < static_cast<int32>(m_Settings.Depth))
            {
                cardinalWalkable[i] = !IsCellBlocked(static_cast<uint32>(nx), static_cast<uint32>(nz));
                outNeighbors[outCount] = CellIndex(static_cast<uint32>(nx), static_cast<uint32>(nz));
                outBaseCosts[outCount] = costs[i];
                ++outCount;
            }
        }

        // Add diagonal neighbors only if both adjacent cardinal cells are walkable.
        for (uint32 i = 4; i < 8; ++i)
        {
            const uint32 diagIdx = i - 4;
            if (!cardinalWalkable[diagCardinalA[diagIdx]] || !cardinalWalkable[diagCardinalB[diagIdx]])
                continue;

            const int32 nx = static_cast<int32>(cx) + dx[i];
            const int32 nz = static_cast<int32>(cz) + dz[i];
            if (nx >= 0 && nx < static_cast<int32>(m_Settings.Width) &&
                nz >= 0 && nz < static_cast<int32>(m_Settings.Depth))
            {
                outNeighbors[outCount] = CellIndex(static_cast<uint32>(nx), static_cast<uint32>(nz));
                outBaseCosts[outCount] = costs[i];
                ++outCount;
            }
        }
    }
    else
    {
        int32 dx[6], dz[6];
        uint32 hexCount = 0;
        HexGrid::GetNeighborOffsets(cz, dx, dz, hexCount);

        for (uint32 i = 0; i < hexCount; ++i)
        {
            const int32 nx = static_cast<int32>(cx) + dx[i];
            const int32 nz = static_cast<int32>(cz) + dz[i];
            if (nx >= 0 && nx < static_cast<int32>(m_Settings.Width) &&
                nz >= 0 && nz < static_cast<int32>(m_Settings.Depth))
            {
                outNeighbors[outCount] = CellIndex(static_cast<uint32>(nx), static_cast<uint32>(nz));
                outBaseCosts[outCount] = 1.0f;
                ++outCount;
            }
        }
    }
}

bool GridMap::ReadView::IsStepWithinLimits(float32 fromHeight, uint32 cellX, uint32 cellZ, float32 baseCost) const
{
    const float32 heightDiff = std::abs(GetCellLocalHeight(cellX, cellZ) - fromHeight);
    if (heightDiff > m_Settings.MaxStepHeight)
        return false;
    const float32 horizontalDist = baseCost * m_Settings.CellSize;
    return horizontalDist <= 0.0f || Mathematics::ToDegrees(std::atan2(heightDiff, horizontalDist)) <= m_Settings.MaxSlope;
}

uint32 GridMap::ReadView::GetWalkableNeighbors(uint32 cellIndex, uint32 agentCellRadius, std::span<uint32, 8> outNeighbors,
                                               std::span<float32, 8> outBaseCosts) const
{
    uint32 neighbors[8];
    float32 baseCosts[8];
    uint32 neighborCount = 0;
    GetNeighbors(cellIndex, neighbors, baseCosts, neighborCount);
    uint32 cellX = 0, cellZ = 0;
    CellFromIndex(cellIndex, cellX, cellZ);
    const float32 height = GetCellLocalHeight(cellX, cellZ);
    uint32 count = 0;
    for (uint32 slot = 0; slot < neighborCount; ++slot)
    {
        uint32 nx = 0, nz = 0;
        CellFromIndex(neighbors[slot], nx, nz);
        if (!IsFootprintClear(nx, nz, agentCellRadius) || !IsStepWithinLimits(height, nx, nz, baseCosts[slot]))
            continue;
        outNeighbors[count] = neighbors[slot];
        outBaseCosts[count] = baseCosts[slot];
        ++count;
    }
    return count;
}

uint32 GridMap::GetWalkableNeighbors(uint32 cellIndex, uint32 agentCellRadius, std::span<uint32, 8> outNeighbors,
                                     std::span<float32, 8> outBaseCosts) const
{
    return ReadView(*this).GetWalkableNeighbors(cellIndex, agentCellRadius, outNeighbors, outBaseCosts);
}

GridMap::GridMap(const GridSettings& settings)
    : m_Settings(settings)
{
    if (m_Settings.Width == 0)
    {
        Logger::Log::Error("[GridMap] Width is 0, defaulting to 1");
        m_Settings.Width = 1;
    }
    if (m_Settings.Depth == 0)
    {
        Logger::Log::Error("[GridMap] Depth is 0, defaulting to 1");
        m_Settings.Depth = 1;
    }
    if (!(m_Settings.CellSize > 0.0f && std::isfinite(m_Settings.CellSize)))
    {
        Logger::Log::Error("[GridMap] CellSize is {} (must be positive and finite), defaulting to 1.0",
                           m_Settings.CellSize);
        m_Settings.CellSize = 1.0f;
    }

    // Overflow check
    const uint64 cellCount64 = static_cast<uint64>(m_Settings.Width) * static_cast<uint64>(m_Settings.Depth);
    if (cellCount64 > static_cast<uint64>(UINT32_MAX))
    {
        Logger::Log::Error("[GridMap] Width*Depth overflows uint32 ({}x{}), clamping to 1x1",
                           m_Settings.Width, m_Settings.Depth);
        m_Settings.Width = 1;
        m_Settings.Depth = 1;
    }

    const uint32 cellCount = m_Settings.Width * m_Settings.Depth;
    m_Costs.resize(cellCount, 1.0f);
    m_Heights.resize(cellCount, 0.0f);
    m_Blocked.resize(cellCount, 0);
    m_DynamicBlocked.resize(cellCount, 0);
    m_Reservations.resize(cellCount);
}

void GridMap::OpenPathSolveWindow() const
{
    m_ReservationMutex.lock_shared();
    m_PathSolveWindows.fetch_add(1, std::memory_order_relaxed);
}

void GridMap::ClosePathSolveWindow() const
{
    m_PathSolveWindows.fetch_sub(1, std::memory_order_relaxed);
    m_ReservationMutex.unlock_shared();
}

GridMap::ReadView GridMap::View() const
{
    assert(m_PathSolveWindows.load(std::memory_order_relaxed) != 0 &&
           "GridMap: a read view was taken outside a path-solve window; open one with OpenPathSolveWindow "
           "(GridMap::FindPath and NavigationWorld::SolveGridPaths do)");
    LabelRegionsIfStale();
    ReadView view(*this);
    view.m_Regions = m_Regions.data();
    return view;
}

void GridMap::LabelRegionsIfStale() const
{
    if (m_RegionsCurrent.load(std::memory_order_acquire))
        return;
    const std::lock_guard lock(m_RegionsMutex);
    if (m_RegionsCurrent.load(std::memory_order_relaxed))
        return;
    GridRegions::Label(m_Settings, m_Blocked, m_Heights, m_RegionSets, m_Regions);
    m_RegionsCurrent.store(true, std::memory_order_release);
}

// Every writer calls this before it takes the reservation lock, so in an
// asserting build a write inside a window fails here before it could block on
// the window's shared lock. No test in such a build can therefore observe that
// the window takes the lock or that a solve takes none. Both hold by
// construction: a solve reads only through a ReadView, which has no locking
// member, and the thread that opened the window runs only its own
// ParallelFor units before it parks, so no other job takes a second shared
// lock on that thread.
void GridMap::AssertNoPathSolveWindow() const
{
    assert(m_PathSolveWindows.load(std::memory_order_relaxed) == 0 &&
           "GridMap: a grid map was written while path solves read it (NavigationWorld::SolveGridPaths); "
           "write maps outside NavigationPathfindingSystem's update");
}

const GridSettings& GridMap::GetSettings() const
{
    return m_Settings;
}

uint32 GridMap::GetCellCount() const
{
    return ReadView(*this).GetCellCount();
}

uint32 GridMap::GetTopologyVersion() const
{
    return m_TopologyVersion;
}

uint32 GridMap::CellIndex(uint32 cellX, uint32 cellZ) const
{
    return ReadView(*this).CellIndex(cellX, cellZ);
}

void GridMap::CellFromIndex(uint32 index, uint32& outCellX, uint32& outCellZ) const
{
    ReadView(*this).CellFromIndex(index, outCellX, outCellZ);
}

bool GridMap::IsValidCell(uint32 cellX, uint32 cellZ) const
{
    return ReadView(*this).IsValidCell(cellX, cellZ);
}

float32 GridMap::GetCellCost(uint32 cellX, uint32 cellZ) const
{
    return ReadView(*this).GetCellCost(cellX, cellZ);
}

void GridMap::SetCellCost(uint32 cellX, uint32 cellZ, float32 cost)
{
    AssertNoPathSolveWindow();
    if (!IsValidCell(cellX, cellZ))
        return;
    m_Costs[CellIndex(cellX, cellZ)] = cost;
    ++m_TopologyVersion;
}

bool GridMap::IsCellBlocked(uint32 cellX, uint32 cellZ) const
{
    return ReadView(*this).IsCellBlocked(cellX, cellZ);
}

void GridMap::SetCellBlocked(uint32 cellX, uint32 cellZ, bool blocked)
{
    AssertNoPathSolveWindow();
    if (!IsValidCell(cellX, cellZ))
        return;
    uint8& cell = m_Blocked[CellIndex(cellX, cellZ)];
    const uint8 value = blocked ? 1 : 0;
    if (cell != value)
        m_RegionsCurrent.store(false, std::memory_order_relaxed);
    cell = value;
    ++m_TopologyVersion;
}

float32 GridMap::GetCellLocalHeight(uint32 cellX, uint32 cellZ) const
{
    return ReadView(*this).GetCellLocalHeight(cellX, cellZ);
}

void GridMap::SetCellLocalHeight(uint32 cellX, uint32 cellZ, float32 localHeight)
{
    AssertNoPathSolveWindow();
    if (!IsValidCell(cellX, cellZ))
        return;
    float32& cell = m_Heights[CellIndex(cellX, cellZ)];
    if (cell != localHeight)
        m_RegionsCurrent.store(false, std::memory_order_relaxed);
    cell = localHeight;
    ++m_TopologyVersion;
}

void GridMap::SetCellDynamicBlocked(uint32 cellX, uint32 cellZ, bool blocked)
{
    AssertNoPathSolveWindow();
    if (!IsValidCell(cellX, cellZ))
        return;
    m_DynamicBlocked[CellIndex(cellX, cellZ)] = blocked ? 1 : 0;
}

void GridMap::ClearAllDynamicBlocked()
{
    AssertNoPathSolveWindow();
    std::memset(m_DynamicBlocked.data(), 0, m_DynamicBlocked.size());
}

bool GridMap::IsCellDynamicBlocked(uint32 cellX, uint32 cellZ) const
{
    if (!IsValidCell(cellX, cellZ))
        return false;
    return m_DynamicBlocked[CellIndex(cellX, cellZ)] != 0;
}

void GridMap::ReserveCell(uint32 cellX, uint32 cellZ, uint32 agentId, CellStamp stamp, float32 currentTime,
                          float32 expirationTime)
{
    AssertNoPathSolveWindow();
    if (!IsValidCell(cellX, cellZ))
        return;
    const bool occupancy = stamp != CellStamp::Lookahead;
    const bool standing = stamp == CellStamp::StandingBody;
    std::unique_lock lock(m_ReservationMutex);
    const uint32 index = CellIndex(cellX, cellZ);
    auto& reservation = m_Reservations[index];
    const bool sameOwner = reservation.AgentId == agentId;
    // A cell holds one stamp: a lookahead stamp never takes another agent's live body.
    if (!occupancy && !sameOwner && reservation.Occupancy != 0 && reservation.IsActive(currentTime))
        return;
    reservation.AgentId = agentId;
    reservation.ExpirationTime = expirationTime;
    if (sameOwner)
        reservation.Occupancy = (reservation.Occupancy != 0 || occupancy) ? 1 : 0;
    else
        reservation.Occupancy = occupancy ? 1 : 0;
    if (occupancy || !sameOwner)
        reservation.Standing = standing ? 1 : 0;
    if (agentId == 0)
        return;

    auto agentCells = m_AgentCells.find(agentId);
    if (agentCells == m_AgentCells.end())
        agentCells = AddAgentCells(agentId);
    auto& cells = agentCells->second;
    if (std::find(cells.begin(), cells.end(), index) == cells.end())
        cells.PushBack(index);
}

GridMap::AgentCellsMap::iterator GridMap::AddAgentCells(uint32 agentId)
{
    if (m_FreeAgentCells.empty())
    {
        const auto added = m_AgentCells.try_emplace(agentId).first;
        ReserveGeometric(m_FreeAgentCells, m_AgentCells.size());
        return added;
    }
    AgentCellsMap::node_type node = std::move(m_FreeAgentCells.back());
    m_FreeAgentCells.pop_back();
    node.key() = agentId;
    return m_AgentCells.insert(std::move(node)).position;
}

void GridMap::ReleaseAgentCells(AgentCellsMap::iterator agentCells)
{
    agentCells->second.Clear();
    m_FreeAgentCells.push_back(m_AgentCells.extract(agentCells));
}

void GridMap::ClearCellReservation(uint32 cellX, uint32 cellZ)
{
    AssertNoPathSolveWindow();
    if (!IsValidCell(cellX, cellZ))
        return;
    std::unique_lock lock(m_ReservationMutex);
    auto& reservation = m_Reservations[CellIndex(cellX, cellZ)];
    reservation.AgentId = 0;
    reservation.ExpirationTime = 0.0f;
    reservation.Occupancy = 0;
}

CellReservation GridMap::GetCellReservation(uint32 cellX, uint32 cellZ) const
{
    std::shared_lock lock(m_ReservationMutex);
    return ReadView(*this).Reservation(cellX, cellZ);
}

void GridMap::ClearReservationsForAgent(uint32 agentId)
{
    AssertNoPathSolveWindow();
    if (agentId == 0)
        return;
    std::unique_lock lock(m_ReservationMutex);
    auto it = m_AgentCells.find(agentId);
    if (it == m_AgentCells.end())
        return;
    for (uint32 index : it->second)
    {
        if (index < m_Reservations.size() && m_Reservations[index].AgentId == agentId)
        {
            m_Reservations[index].AgentId = 0;
            m_Reservations[index].ExpirationTime = 0.0f;
            m_Reservations[index].Occupancy = 0;
        }
    }
    ReleaseAgentCells(it);
}

void GridMap::ClearExpiredReservations(float32 currentTime)
{
    AssertNoPathSolveWindow();
    std::unique_lock lock(m_ReservationMutex);
    for (auto it = m_AgentCells.begin(); it != m_AgentCells.end();)
    {
        auto& cells = it->second;
        size_t write = 0;
        for (uint32 index : cells)
        {
            if (index >= m_Reservations.size())
                continue;
            auto& reservation = m_Reservations[index];
            if (reservation.AgentId != it->first)
                continue;
            if (reservation.ExpirationTime <= currentTime)
            {
                reservation.AgentId = 0;
                reservation.ExpirationTime = 0.0f;
                reservation.Occupancy = 0;
                continue;
            }
            cells[write++] = index;
        }
        cells.Resize(write, 0u);
        const auto next = std::next(it);
        if (cells.Empty())
            ReleaseAgentCells(it);
        it = next;
    }

    // Orphans (cleared from a list without zeroing, or stolen then abandoned).
    for (auto& reservation : m_Reservations)
    {
        if (reservation.AgentId != 0 && reservation.ExpirationTime <= currentTime)
        {
            reservation.AgentId = 0;
            reservation.ExpirationTime = 0.0f;
            reservation.Occupancy = 0;
        }
    }
}

bool GridMap::IsOccupiedByOther(uint32 cellX, uint32 cellZ, uint32 excludeAgentId,
                                float32 currentTime) const
{
    if (!IsValidCell(cellX, cellZ))
        return false;
    std::shared_lock lock(m_ReservationMutex);
    const auto& reservation = m_Reservations[CellIndex(cellX, cellZ)];
    return reservation.Occupancy != 0 && reservation.IsActive(currentTime) &&
           reservation.AgentId != excludeAgentId;
}

uint32 GridMap::GetReservedAgentCount() const
{
    std::shared_lock lock(m_ReservationMutex);
    return static_cast<uint32>(m_AgentCells.size());
}

bool GridMap::ReadView::LocalToCell(const Mathematics::Vector3& local, uint32& outCellX, uint32& outCellZ) const
{
    if (m_Settings.Type == GridType::Square)
    {
        // The range test runs on the floored floats before the cast: NaN, the infinities and values that no
        // uint32 holds fail it. 2^32 is exact as a float. The grid's bounds are then compared as integers.
        constexpr float32 kUint32Bound = 4294967296.0f;
        const float32 cellX = std::floor(local.x / m_Settings.CellSize);
        const float32 cellZ = std::floor(local.z / m_Settings.CellSize);
        if (!(cellX >= 0.0f && cellX < kUint32Bound && cellZ >= 0.0f && cellZ < kUint32Bound))
            return false;

        const uint32 column = static_cast<uint32>(cellX);
        const uint32 row = static_cast<uint32>(cellZ);
        if (column >= m_Settings.Width || row >= m_Settings.Depth)
            return false;

        outCellX = column;
        outCellZ = row;
        return true;
    }
    else
    {
        int32 col = 0, row = 0;
        if (!HexGrid::LocalToHex(local.x, local.z, m_Settings.CellSize, col, row))
            return false;

        if (col < 0 || col >= static_cast<int32>(m_Settings.Width) ||
            row < 0 || row >= static_cast<int32>(m_Settings.Depth))
        {
            return false;
        }

        outCellX = static_cast<uint32>(col);
        outCellZ = static_cast<uint32>(row);
        return true;
    }
}

Mathematics::Vector3 GridMap::ReadView::CellCenter(uint32 cellX, uint32 cellZ) const
{
    Mathematics::Vector3 center(0.0f, GetCellLocalHeight(cellX, cellZ), 0.0f);
    if (m_Settings.Type == GridType::Square)
    {
        center.x = (static_cast<float32>(cellX) + 0.5f) * m_Settings.CellSize;
        center.z = (static_cast<float32>(cellZ) + 0.5f) * m_Settings.CellSize;
    }
    else
    {
        HexGrid::HexToLocal(cellX, cellZ, m_Settings.CellSize, center.x, center.z);
    }
    return center;
}

bool GridMap::LocalToCell(const Mathematics::Vector3& local, uint32& outCellX, uint32& outCellZ) const
{
    return ReadView(*this).LocalToCell(local, outCellX, outCellZ);
}

Mathematics::Vector3 GridMap::CellCenter(uint32 cellX, uint32 cellZ) const
{
    return ReadView(*this).CellCenter(cellX, cellZ);
}

uint32 GridMap::FootprintRadiusInCells(float32 agentRadius) const
{
    return FootprintCells(m_Settings, agentRadius);
}

uint32 GridMap::GetNeighborCells(uint32 cellX, uint32 cellZ,
                                 uint32* outCellX, uint32* outCellZ, uint32 maxNeighbors) const
{
    uint32 count = 0;
    if (m_Settings.Type == GridType::Hex)
    {
        int32 dx[6], dz[6];
        uint32 hexCount = 0;
        HexGrid::GetNeighborOffsets(cellZ, dx, dz, hexCount);
        for (uint32 i = 0; i < hexCount && count < maxNeighbors; ++i)
        {
            const int32 nx = static_cast<int32>(cellX) + dx[i];
            const int32 nz = static_cast<int32>(cellZ) + dz[i];
            if (nx >= 0 && nx < static_cast<int32>(m_Settings.Width) &&
                nz >= 0 && nz < static_cast<int32>(m_Settings.Depth))
            {
                outCellX[count] = static_cast<uint32>(nx);
                outCellZ[count] = static_cast<uint32>(nz);
                ++count;
            }
        }
    }
    else
    {
        static constexpr int32 kDx[] = {0, 0, 1, -1, 1, -1, 1, -1};
        static constexpr int32 kDz[] = {-1, 1, 0, 0, -1, -1, 1, 1};
        for (uint32 i = 0; i < 8 && count < maxNeighbors; ++i)
        {
            const int32 nx = static_cast<int32>(cellX) + kDx[i];
            const int32 nz = static_cast<int32>(cellZ) + kDz[i];
            if (nx >= 0 && nx < static_cast<int32>(m_Settings.Width) &&
                nz >= 0 && nz < static_cast<int32>(m_Settings.Depth))
            {
                outCellX[count] = static_cast<uint32>(nx);
                outCellZ[count] = static_cast<uint32>(nz);
                ++count;
            }
        }
    }
    return count;
}

PathStatus GridMap::FindPath(const PathRequest& request, PathBuffer& pathBuffer, PathHandle& outPath) const
{
    // One solver per thread, so its scratch is reused across that thread's solves instead of being
    // allocated per solve. A solve never yields, so it runs to completion on the thread it started on.
    static thread_local AStarSolver solver;
    return FindPath(request, solver, pathBuffer, outPath);
}

PathStatus GridMap::FindPath(const PathRequest& request, AStarSolver& solver, PathBuffer& pathBuffer,
                             PathHandle& outPath) const
{
    std::vector<Mathematics::WorldPosition> worldPoints;
    GridSolveRecord record;
    PathStatus status = PathStatus::Failed;
    {
        const ScopedPathSolveWindow window(*this);
        status = FindPathPoints(request, solver, worldPoints, record);
    }
    if (status == PathStatus::Complete)
        outPath = pathBuffer.AllocatePath(worldPoints.data(), static_cast<uint32>(worldPoints.size()));
    return status;
}

PathStatus GridMap::FindPathPoints(const PathRequest& request, AStarSolver& solver,
                                   std::vector<Mathematics::WorldPosition>& outPoints, GridSolveRecord& outRecord) const
{
    outPoints.clear();
    outRecord = GridSolveRecord{};
    const ReadView view = View();
    uint32 startCellX = 0, startCellZ = 0;
    uint32 endCellX = 0, endCellZ = 0;

    const Mathematics::Vector3 start = view.GetSettings().ToLocal(request.Start);
    const Mathematics::Vector3 end = view.GetSettings().ToLocal(request.End);
    if (!view.LocalToCell(start, startCellX, startCellZ))
        return PathStatus::Failed;
    if (!view.LocalToCell(end, endCellX, endCellZ))
        return PathStatus::Failed;

    const uint32 startIndex = view.CellIndex(startCellX, startCellZ);
    const uint32 endIndex = view.CellIndex(endCellX, endCellZ);

    const uint32 agentCellRadius = FootprintCells(view.GetSettings(), request.AgentRadius);
    outRecord.StartX = startCellX;
    outRecord.StartZ = startCellZ;
    outRecord.GoalX = endCellX;
    outRecord.GoalZ = endCellZ;
    outRecord.AgentCellRadius = agentCellRadius;

    std::vector<uint32> cellPath;
    outRecord.End = solver.Solve(view, startIndex, endIndex, request.ExcludeAgentId, request.CurrentTime,
                                 agentCellRadius, cellPath, outRecord.Expansions);
    if (outRecord.End != GridSolveEnd::Reached)
        return PathStatus::Failed;

    outPoints.reserve(cellPath.size());

    for (uint32 cellIndex : cellPath)
    {
        uint32 cx = 0, cz = 0;
        view.CellFromIndex(cellIndex, cx, cz);
        outPoints.push_back(view.GetSettings().ToWorld(view.CellCenter(cx, cz)));
    }
    // The solve reached the walkable end cell, so the path ends at the requested point inside it.
    // The cells between keep their centers.
    outPoints.back().X = request.End.X;
    outPoints.back().Z = request.End.Z;

    if (request.SmoothPath && outPoints.size() > 2)
    {
        PathSmoother::Smooth(view, outPoints, request.AgentRadius, request.ExcludeAgentId, request.CurrentTime);
    }

    return PathStatus::Complete;
}

// Reads only the blocked arrays, as Raycast does.
bool GridMap::IsPointNavigable(const Mathematics::WorldPosition& point, float32 radius) const
{
    const Mathematics::Vector3 at = m_Settings.ToLocal(point);
    return ReadView(*this).IsSegmentClear(at, at, radius);
}

bool GridMap::GetClosestNavigablePoint(const Mathematics::WorldPosition& point, float32 searchRadius,
                                       Mathematics::WorldPosition& outPoint) const
{
    uint32 startCellX = 0, startCellZ = 0;
    Mathematics::Vector3 clamped = m_Settings.ToLocal(point);

    // Clamp the query point to grid bounds for the BFS start
    clamped.x = std::max(0.0f, std::min(clamped.x, m_Settings.Width * m_Settings.CellSize - 0.01f));
    clamped.z = std::max(0.0f, std::min(clamped.z, m_Settings.Depth * m_Settings.CellSize - 0.01f));

    if (!LocalToCell(clamped, startCellX, startCellZ))
        return false;

    // If the start cell is navigable, return its center
    if (!IsCellBlocked(startCellX, startCellZ))
    {
        outPoint = m_Settings.ToWorld(CellCenter(startCellX, startCellZ));
        return true;
    }

    // BFS spiral outward using a bounded visited set (only allocate within search region)
    // Width + Depth cells reach every cell: a larger search radius, or one that no cell count holds, takes that
    // count. A NaN or negative search radius searches nothing.
    const uint32 wholeGrid = m_Settings.Width + m_Settings.Depth;
    const float32 searchCells = searchRadius / m_Settings.CellSize;
    if (std::isnan(searchCells))
        return false;
    uint32 maxRadius = 0;
    if (!Math::TryCeilToInteger(std::min(searchCells, static_cast<float32>(wholeGrid)), maxRadius))
        return false;
    // Squares in uint64: a uint32 square wraps from 65536 cells.
    const uint64 maxRadiusSq = static_cast<uint64>(maxRadius) * maxRadius;

    // Compute BFS region bounds clamped to grid
    const uint32 minBfsX = (startCellX > maxRadius) ? (startCellX - maxRadius) : 0;
    const uint32 minBfsZ = (startCellZ > maxRadius) ? (startCellZ - maxRadius) : 0;
    const uint32 maxBfsX = std::min(startCellX + maxRadius, m_Settings.Width - 1);
    const uint32 maxBfsZ = std::min(startCellZ + maxRadius, m_Settings.Depth - 1);
    const uint32 regionW = maxBfsX - minBfsX + 1;
    const uint32 regionD = maxBfsZ - minBfsZ + 1;

    std::vector<uint8> visited(regionW * regionD, 0);
    auto regionIndex = [&](uint32 cx, uint32 cz) { return (cz - minBfsZ) * regionW + (cx - minBfsX); };

    struct BfsEntry
    {
        uint32 CellX;
        uint32 CellZ;
    };

    std::queue<BfsEntry> frontier;
    frontier.push({startCellX, startCellZ});
    visited[regionIndex(startCellX, startCellZ)] = 1;

    while (!frontier.empty())
    {
        BfsEntry current = frontier.front();
        frontier.pop();

        // Use GetNeighborCells to get correct neighbors for both square and hex grids
        uint32 neighX[8], neighZ[8];
        uint32 neighCount = GetNeighborCells(current.CellX, current.CellZ, neighX, neighZ, 8);

        for (uint32 i = 0; i < neighCount; ++i)
        {
            const uint32 unx = neighX[i];
            const uint32 unz = neighZ[i];

            if (unx < minBfsX || unx > maxBfsX || unz < minBfsZ || unz > maxBfsZ)
                continue;

            const uint32 rIdx = regionIndex(unx, unz);

            if (visited[rIdx])
                continue;
            visited[rIdx] = 1;

            // Circular distance check (squared cell distance)
            const uint32 dx = (unx > startCellX) ? (unx - startCellX) : (startCellX - unx);
            const uint32 dz = (unz > startCellZ) ? (unz - startCellZ) : (startCellZ - unz);
            if (static_cast<uint64>(dx) * dx + static_cast<uint64>(dz) * dz > maxRadiusSq)
                continue;

            if (!IsCellBlocked(unx, unz))
            {
                outPoint = m_Settings.ToWorld(CellCenter(unx, unz));
                return true;
            }

            frontier.push({unx, unz});
        }
    }

    return false;
}

// Reads only the blocked and height arrays, which no writer touches inside a
// path-solve window, so it needs no window of its own.
bool GridMap::Raycast(const Mathematics::WorldPosition& start, const Mathematics::WorldPosition& end,
                      Mathematics::WorldPosition& outHit) const
{
    Mathematics::Vector3 hit;
    if (!ReadView(*this).Raycast(m_Settings.ToLocal(start), m_Settings.ToLocal(end), hit))
        return false;
    outHit = m_Settings.ToWorld(hit);
    return true;
}

bool GridMap::IsSegmentClear(const Mathematics::Vector3& start, const Mathematics::Vector3& end,
                             float32 radius, const CellRange* openCells) const
{
    return ReadView(*this).IsSegmentClear(start, end, radius, openCells);
}

bool GridMap::ReadView::IsSegmentClear(const Mathematics::Vector3& start, const Mathematics::Vector3& end,
                                        float32 radius, const CellRange* openCells) const
{
    assert((radius > 0.0f || openCells == nullptr) && "GridMap: Raycast's line test has no open cells");
    uint32 cellX = 0, cellZ = 0;
    if (!LocalToCell(start, cellX, cellZ))
        return false;
    if (IsCellBlocked(cellX, cellZ) &&
        !(openCells && openCells->Contains(static_cast<int32>(cellX), static_cast<int32>(cellZ))))
        return false;
    if (radius <= 0.0f)
    {
        // Off the grid counts as blocked at every radius. Raycast answers no hit for an end that LocalToCell
        // refuses, so test the end here.
        if (!LocalToCell(end, cellX, cellZ))
            return false;
        Mathematics::Vector3 hit;
        return !Raycast(start, end, hit);
    }
    // No cell holds an end that is not finite. Test it here: std::min and std::max below drop a NaN.
    if (!std::isfinite(end.x) || !std::isfinite(end.z))
        return false;

    // Cell (x, z) is the rectangle LocalToCell maps to it: centred on CellCenter, a cell wide and a
    // row apart, odd rows of a hex grid shifted by `oddRowShift`. Off the grid counts as blocked,
    // except inside `openCells`.
    const Mathematics::Vector3 first = CellCenter(0, 0);
    const Mathematics::Vector3 nextRow = CellCenter(0, 1);
    const float32 cellSize = m_Settings.CellSize;
    const float32 rowSpacing = nextRow.z - first.z;
    const float32 oddRowShift = nextRow.x - first.x;
    const float32 radiusSq = radius * radius;
    const float32 deltaZ = end.z - start.z;

    // A disc that reaches a row or a column past the int32 range touches cells off the grid that no
    // CellRange holds, so the segment is not clear.
    int32 firstRow = 0, lastRow = 0;
    if (!FloorToCellIndex((std::min(start.z, end.z) - radius) / rowSpacing, firstRow) ||
        !FloorToCellIndex((std::max(start.z, end.z) + radius) / rowSpacing, lastRow))
    {
        return false;
    }
    for (int32 row = firstRow; row <= lastRow; ++row)
    {
        // The stretch of the segment within `radius` of the row's band, widened by `radius` along X:
        // every cell of the row the swept disc can reach lies under it.
        const float32 bandMinZ = static_cast<float32>(row) * rowSpacing - radius;
        const float32 bandMaxZ = bandMinZ + rowSpacing + 2.0f * radius;
        float32 enter = 0.0f, leave = 1.0f;
        if (deltaZ != 0.0f)
        {
            enter = std::max(0.0f, std::min((bandMinZ - start.z) / deltaZ, (bandMaxZ - start.z) / deltaZ));
            leave = std::min(1.0f, std::max((bandMinZ - start.z) / deltaZ, (bandMaxZ - start.z) / deltaZ));
        }
        else if (start.z < bandMinZ || start.z > bandMaxZ)
        {
            continue;
        }
        if (enter > leave)
            continue;
        const float32 enterX = start.x + (end.x - start.x) * enter;
        const float32 leaveX = start.x + (end.x - start.x) * leave;
        const float32 shift = (row & 1) != 0 ? oddRowShift : 0.0f;
        int32 firstColumn = 0, lastColumn = 0;
        if (!FloorToCellIndex((std::min(enterX, leaveX) - radius - shift) / cellSize, firstColumn) ||
            !FloorToCellIndex((std::max(enterX, leaveX) + radius - shift) / cellSize, lastColumn))
        {
            return false;
        }

        for (int32 column = firstColumn; column <= lastColumn; ++column)
        {
            const bool onGrid = row >= 0 && column >= 0 && row < static_cast<int32>(m_Settings.Depth) &&
                                column < static_cast<int32>(m_Settings.Width);
            if (openCells && openCells->Contains(column, row))
                continue;
            if (onGrid && !IsCellBlocked(static_cast<uint32>(column), static_cast<uint32>(row)))
                continue;
            CellRectangle cell;
            cell.MinX = shift + static_cast<float32>(column) * cellSize;
            cell.MaxX = cell.MinX + cellSize;
            cell.MinZ = static_cast<float32>(row) * rowSpacing;
            cell.MaxZ = cell.MinZ + rowSpacing;
            if (SegmentRectangleDistanceSq(start.x, start.z, end.x, end.z, cell) < radiusSq)
                return false;
        }
    }
    return true;
}

bool GridMap::ReadView::Raycast(const Mathematics::Vector3& start, const Mathematics::Vector3& end,
                                Mathematics::Vector3& outHit) const
{
    uint32 startCellX = 0, startCellZ = 0;
    uint32 endCellX = 0, endCellZ = 0;

    if (!LocalToCell(start, startCellX, startCellZ))
        return false;
    if (!LocalToCell(end, endCellX, endCellZ))
        return false;

    // Bresenham line algorithm
    int32 x0 = static_cast<int32>(startCellX);
    int32 z0 = static_cast<int32>(startCellZ);
    const int32 x1 = static_cast<int32>(endCellX);
    const int32 z1 = static_cast<int32>(endCellZ);

    const int32 dx = std::abs(x1 - x0);
    const int32 dz = std::abs(z1 - z0);
    const int32 sx = (x0 < x1) ? 1 : -1;
    const int32 sz = (z0 < z1) ? 1 : -1;
    int32 err = dx - dz;

    while (true)
    {
        if (x0 >= 0 && x0 < static_cast<int32>(m_Settings.Width) &&
            z0 >= 0 && z0 < static_cast<int32>(m_Settings.Depth))
        {
            const uint32 ux = static_cast<uint32>(x0);
            const uint32 uz = static_cast<uint32>(z0);

            if (IsCellBlocked(ux, uz))
            {
                outHit = CellCenter(ux, uz);
                return true;
            }
        }

        if (x0 == x1 && z0 == z1)
            break;

        const int32 e2 = 2 * err;
        const bool stepX = (e2 > -dz);
        const bool stepZ = (e2 < dx);

        // If both X and Z step simultaneously (diagonal move), check the two
        // intermediate cardinal cells to prevent the ray cutting through wall corners.
        if (stepX && stepZ)
        {
            const int32 adjX = x0 + sx;
            const int32 adjZ = z0 + sz;
            bool xBlocked = (adjX >= 0 && adjX < static_cast<int32>(m_Settings.Width) &&
                             z0 >= 0 && z0 < static_cast<int32>(m_Settings.Depth) &&
                             IsCellBlocked(static_cast<uint32>(adjX), static_cast<uint32>(z0)));
            bool zBlocked = (x0 >= 0 && x0 < static_cast<int32>(m_Settings.Width) &&
                             adjZ >= 0 && adjZ < static_cast<int32>(m_Settings.Depth) &&
                             IsCellBlocked(static_cast<uint32>(x0), static_cast<uint32>(adjZ)));
            if (xBlocked || zBlocked)
            {
                // Hit a wall corner — report the current cell as the hit point
                if (x0 >= 0 && x0 < static_cast<int32>(m_Settings.Width) &&
                    z0 >= 0 && z0 < static_cast<int32>(m_Settings.Depth))
                {
                    outHit = CellCenter(static_cast<uint32>(x0), static_cast<uint32>(z0));
                    return true;
                }
            }
        }

        if (stepX)
        {
            err -= dz;
            x0 += sx;
        }
        if (stepZ)
        {
            err += dx;
            z0 += sz;
        }
    }

    return false;
}

const float32* GridMap::GetCostData() const
{
    return m_Costs.data();
}

const uint8* GridMap::GetBlockedData() const
{
    return m_Blocked.data();
}

} // namespace GameEngine::Pathfinding
