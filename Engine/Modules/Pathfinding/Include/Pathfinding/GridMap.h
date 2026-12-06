#pragma once

#include "Pathfinding/INavigationMap.h"
#include "Pathfinding/PathfindingTypes.h"
#include "Types/DisjointSets.h"
#include "Types/InlineVector.h"

#include <atomic>
#include <cassert>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <vector>

namespace GameEngine::Pathfinding
{

class AStarSolver;

// The kind of a cell stamp. A body stamp marks the cell an agent's body is in now
// (CellReservation::Occupancy); a standing body is one with no destination (CellReservation::Standing).
enum class CellStamp : uint8
{
    Lookahead,
    MovingBody,
    StandingBody
};

class GridMap : public INavigationMap
{
public:
    // The cells from (MinX, MinZ) to (MaxX, MaxZ), both corners included. A
    // range can reach past the grid's edge, so it can hold cells off the grid.
    struct CellRange
    {
        int32 MinX = 0;
        int32 MinZ = 0;
        int32 MaxX = 0;
        int32 MaxZ = 0;

        bool Contains(int32 cellX, int32 cellZ) const
        {
            return cellX >= MinX && cellX <= MaxX && cellZ >= MinZ && cellZ <= MaxZ;
        }
    };

    // Lock-free read access to the cells and the regions for path solves. A view
    // is valid only inside a path-solve window (OpenPathSolveWindow), which keeps
    // every writer out; take one per window with View().
    class ReadView
    {
    public:
        const GridSettings& GetSettings() const { return m_Settings; }
        uint32 GetCellCount() const { return m_Settings.Width * m_Settings.Depth; }
        uint32 CellIndex(uint32 cellX, uint32 cellZ) const { return cellZ * m_Settings.Width + cellX; }
        void CellFromIndex(uint32 index, uint32& outCellX, uint32& outCellZ) const
        {
            outCellX = index % m_Settings.Width;
            outCellZ = index / m_Settings.Width;
        }
        bool IsValidCell(uint32 cellX, uint32 cellZ) const
        {
            return cellX < m_Settings.Width && cellZ < m_Settings.Depth;
        }
        // Static or dynamic; a cell off the grid counts as blocked.
        bool IsCellBlocked(uint32 cellX, uint32 cellZ) const
        {
            if (!IsValidCell(cellX, cellZ))
                return true;
            const uint32 index = CellIndex(cellX, cellZ);
            return m_Blocked[index] != 0 || m_DynamicBlocked[index] != 0;
        }
        /// The cell's height in meters, as an offset from GridSettings::Origin.Y; 0 for a cell off the grid.
        float32 GetCellLocalHeight(uint32 cellX, uint32 cellZ) const
        {
            return IsValidCell(cellX, cellZ) ? m_Heights[CellIndex(cellX, cellZ)] : 0.0f;
        }
        float32 GetCellCost(uint32 cellX, uint32 cellZ) const
        {
            return IsValidCell(cellX, cellZ) ? m_Costs[CellIndex(cellX, cellZ)] : 1.0f;
        }
        CellReservation Reservation(uint32 cellX, uint32 cellZ) const
        {
            return IsValidCell(cellX, cellZ) ? m_Reservations[CellIndex(cellX, cellZ)] : CellReservation{};
        }
        // False when no path joins the two cells for any agent (GridRegions); true
        // does not mean a path exists. Both cells are on the grid and statically
        // open, and the view comes from View().
        bool InSameRegion(uint32 firstIndex, uint32 secondIndex) const
        {
            assert(m_Regions != nullptr && "GridMap: regions were read from a view View() did not make");
            return m_Regions[firstIndex] == m_Regions[secondIndex];
        }

        // The grid's cell functions take and return offsets from GridSettings::Origin (GridSettings::ToLocal).
        // The cell under the offset; Y is not read.
        bool LocalToCell(const Mathematics::Vector3& local, uint32& outCellX, uint32& outCellZ) const;
        // The cell's center, with Y the cell's height.
        Mathematics::Vector3 CellCenter(uint32 cellX, uint32 cellZ) const;
        // First blocked cell on the grid line from start to end, corners included; GridMap::Raycast's
        // contract. The Y of start and end is not read; the hit is the blocked cell's CellCenter.
        bool Raycast(const Mathematics::Vector3& start, const Mathematics::Vector3& end,
                     Mathematics::Vector3& outHit) const;
        // True when the start's cell is open and a disc of `radius` that goes from start to end keeps
        // `radius` from every blocked or off-grid cell outside `openCells`. A zero radius refuses an end off
        // the grid, then tests the line as Raycast does, and takes no `openCells`. The Y of start and end is not read.
        bool IsSegmentClear(const Mathematics::Vector3& start, const Mathematics::Vector3& end,
                            float32 radius, const CellRange* openCells = nullptr) const;

    private:
        friend class GridMap;
        friend class AStarSolver;
        explicit ReadView(const GridMap& map);

        // The cells next to the cell, with the cost of each step in cells: on a square grid the four cardinals,
        // then each diagonal whose two cardinals are open, so no step cuts a corner; on a hex grid the six.
        void GetNeighbors(uint32 cellIndex, uint32* outNeighbors, float32* outBaseCosts, uint32& outCount) const;
        // True when an agent of `agentCellRadius` cells fits on the cell: the square of cells around it is on
        // the grid and open. A zero radius tests the cell only.
        bool IsFootprintClear(uint32 cellX, uint32 cellZ, uint32 agentCellRadius) const
        {
            const int32 radius = static_cast<int32>(agentCellRadius);
            for (int32 offsetZ = -radius; offsetZ <= radius; ++offsetZ)
            {
                for (int32 offsetX = -radius; offsetX <= radius; ++offsetX)
                {
                    const int32 footprintX = static_cast<int32>(cellX) + offsetX;
                    const int32 footprintZ = static_cast<int32>(cellZ) + offsetZ;
                    if (footprintX < 0 || footprintZ < 0 ||
                        IsCellBlocked(static_cast<uint32>(footprintX), static_cast<uint32>(footprintZ)))
                        return false;
                }
            }
            return true;
        }
        // True when the step from a cell at `fromHeight` onto the cell, `baseCost` cells across, is within the
        // grid's step height and slope. It reads the same in both directions.
        bool IsStepWithinLimits(float32 fromHeight, uint32 cellX, uint32 cellZ, float32 baseCost) const;
        // The neighbors (GetNeighbors) that an agent of `agentCellRadius` cells steps to from the cell: its
        // footprint fits there and the step is within the limits. Returns their count.
        uint32 GetWalkableNeighbors(uint32 cellIndex, uint32 agentCellRadius, std::span<uint32, 8> outNeighbors,
                                    std::span<float32, 8> outBaseCosts) const;

        GridSettings m_Settings;
        const float32* m_Costs;
        const float32* m_Heights;
        const uint8* m_Blocked;
        const uint8* m_DynamicBlocked;
        const CellReservation* m_Reservations;
        const uint32* m_Regions = nullptr;
    };

    explicit GridMap(const GridSettings& settings);

    // INavigationMap. Opens a path-solve window for the one solve.
    // GridMap::FindPath called directly, on a standalone grid map or on a
    // world's grid map through GetGridMap/GetMap, solves on the calling
    // thread's solver (static thread_local). That scratch lives as long as the
    // thread, and the world neither frees nor reports it. Solve through
    // NavigationWorld::FindPath or SolveGridPaths to use the world's solvers.
    PathStatus FindPath(const PathRequest& request, PathBuffer& pathBuffer, PathHandle& outPath) const override;
    // True when the point's cell is open and a disc of `radius` around the
    // point stays on the grid and at least `radius` from every blocked cell's
    // rectangle (ReadView::IsSegmentClear with start and end at the point).
    bool IsPointNavigable(const Mathematics::WorldPosition& point, float32 radius) const override;
    bool GetClosestNavigablePoint(const Mathematics::WorldPosition& point, float32 searchRadius,
                                  Mathematics::WorldPosition& outPoint) const override;
    bool Raycast(const Mathematics::WorldPosition& start, const Mathematics::WorldPosition& end,
                 Mathematics::WorldPosition& outHit) const override;
    // ReadView::IsSegmentClear on this map, between offsets from the origin. Like Raycast it reads only
    // the blocked arrays, so it needs no path-solve window.
    bool IsSegmentClear(const Mathematics::Vector3& start, const Mathematics::Vector3& end,
                        float32 radius, const CellRange* openCells = nullptr) const;
    // The neighbors an agent of `agentCellRadius` cells steps to from the cell, with the cost of each step in
    // cells: the path solver's graph. It reads only the blocked arrays and the heights, so it needs no
    // path-solve window. Returns their count.
    uint32 GetWalkableNeighbors(uint32 cellIndex, uint32 agentCellRadius, std::span<uint32, 8> outNeighbors,
                                std::span<float32, 8> outBaseCosts) const;

    // Configuration
    const GridSettings& GetSettings() const;
    uint32 GetCellCount() const;
    uint32 GetTopologyVersion() const;

    // Cell data
    float32 GetCellCost(uint32 cellX, uint32 cellZ) const;
    void SetCellCost(uint32 cellX, uint32 cellZ, float32 cost);
    bool IsCellBlocked(uint32 cellX, uint32 cellZ) const;
    void SetCellBlocked(uint32 cellX, uint32 cellZ, bool blocked);
    /// The cell's height in meters, as an offset from GridSettings::Origin.Y; 0 for a cell off the grid.
    /// The world height is GetSettings().ToWorld(CellCenter(cellX, cellZ)).Y.
    float32 GetCellLocalHeight(uint32 cellX, uint32 cellZ) const;
    /// Sets the cell's height in meters, as an offset from GridSettings::Origin.Y (GridSettings::ToLocal
    /// gives it from a world point). A cell off the grid is ignored.
    void SetCellLocalHeight(uint32 cellX, uint32 cellZ, float32 localHeight);

    // Dynamic obstacle blocking (cleared and rebuilt each frame)
    void SetCellDynamicBlocked(uint32 cellX, uint32 cellZ, bool blocked);
    void ClearAllDynamicBlocked();
    bool IsCellDynamicBlocked(uint32 cellX, uint32 cellZ) const;

    // Reservations (for grid-based obstacle avoidance)
    // Stamps the cell for `agentId` until `expirationTime`. A Lookahead stamp leaves a cell that holds
    // another agent's body live at `currentTime`.
    void ReserveCell(uint32 cellX, uint32 cellZ, uint32 agentId, CellStamp stamp, float32 currentTime,
                     float32 expirationTime);
    void ClearCellReservation(uint32 cellX, uint32 cellZ);
    void ClearReservationsForAgent(uint32 agentId);
    CellReservation GetCellReservation(uint32 cellX, uint32 cellZ) const;
    void ClearExpiredReservations(float32 currentTime);
    bool IsOccupiedByOther(uint32 cellX, uint32 cellZ, uint32 excludeAgentId,
                           float32 currentTime) const;
    // Live agents that currently have at least one stamped cell. Peak
    // concurrent, not lifetime spawned ids.
    uint32 GetReservedAgentCount() const;

    // Coordinate conversion, in offsets from GridSettings::Origin (GridSettings::ToLocal, ToWorld): the
    // cell under an offset, whose Y is not read, and a cell's center, with Y the cell's height.
    bool LocalToCell(const Mathematics::Vector3& local, uint32& outCellX, uint32& outCellZ) const;
    Mathematics::Vector3 CellCenter(uint32 cellX, uint32 cellZ) const;

    // Cells covered either side of the center by an agent of this radius: zero within one cell or for NaN,
    // else ceil(radius / cellSize) capped at Width + Depth, past every edge. Stamping a body and testing for
    // one share this definition, so they cannot disagree about which cells a footprint covers.
    uint32 FootprintRadiusInCells(float32 agentRadius) const;

    // Index helpers
    uint32 CellIndex(uint32 cellX, uint32 cellZ) const;
    void CellFromIndex(uint32 index, uint32& outCellX, uint32& outCellZ) const;
    bool IsValidCell(uint32 cellX, uint32 cellZ) const;

    // Get neighbor cell coordinates for the given cell.
    // Returns the count of valid neighbors written to outCellX/outCellZ arrays.
    // Arrays must be at least 8 elements (max 8 for square, 6 for hex).
    uint32 GetNeighborCells(uint32 cellX, uint32 cellZ,
                            uint32* outCellX, uint32* outCellZ, uint32 maxNeighbors) const;

    // A path-solve window spans path solves that read this map through a
    // ReadView, from one thread (FindPath) or from several
    // (NavigationWorld::SolveGridPaths). Opening it takes the reservation lock
    // shared, once for the whole window, so a reservation writer on another
    // thread waits for the close; the other arrays are not synchronised, so
    // every writer asserts (Debug, DebugFast) that no window is open. Each open
    // is matched by one close on the same thread, and a thread does not open a
    // second window on a map while it holds one (the shared lock is not
    // recursive).
    void OpenPathSolveWindow() const;
    void ClosePathSolveWindow() const;
    // The cells as a ReadView, regions included; asserts (Debug, DebugFast) that a path-solve window is open. The
    // first view on a new map or after a change to a cell's static blocked flag or height labels the regions
    // (GridRegions) once, on the thread that asks first; views on other threads wait for it.
    ReadView View() const;

    // Debug data (raw arrays, size = Width * Depth)
    const float32* GetCostData() const;
    const uint8* GetBlockedData() const;

private:
    // NavigationWorld solves its grid maps on solvers it owns.
    friend class NavigationWorld;

    // FindPath on `solver`'s scratch.
    PathStatus FindPath(const PathRequest& request, AStarSolver& solver, PathBuffer& pathBuffer,
                        PathHandle& outPath) const;
    // FindPath inside an open path-solve window, without the PathBuffer: reads through View() and
    // writes only outPoints (a Complete path, cleared first) and outRecord (Microseconds stays 0).
    // Solves on several threads, each on its own solver, may run at once inside one window.
    PathStatus FindPathPoints(const PathRequest& request, AStarSolver& solver, std::vector<Mathematics::WorldPosition>& outPoints,
                              GridSolveRecord& outRecord) const;

    GridSettings m_Settings;
    std::vector<float32> m_Costs;
    std::vector<float32> m_Heights;
    std::vector<uint8> m_Blocked;
    std::vector<uint8> m_DynamicBlocked;
    std::vector<CellReservation> m_Reservations;

    // Cell indices per AgentId, so ClearReservationsForAgent is O(stamped cells) and ReserveCell finds a list in O(1).
    // An index whose cell another agent took is skipped. A clear takes the node out, so the map's size is the count of
    // live agents. An agent stamps a few cells, so four are held inline.
    using AgentCellsMap = std::unordered_map<uint32, InlineVector<uint32, 4>>;
    AgentCellsMap m_AgentCells;

    // Nodes taken out of m_AgentCells, each with an empty list that keeps its storage. An agent
    // that stamps again takes one, so a stamp each frame asks no memory. The capacity holds every
    // node made, so a release asks no memory either.
    std::vector<AgentCellsMap::node_type> m_FreeAgentCells;

    // Guards m_Reservations, m_AgentCells and m_FreeAgentCells. Writers (ReserveCell, ClearCellReservation,
    // ClearReservationsForAgent, ClearExpiredReservations) take a unique_lock. Readers (GetCellReservation,
    // IsOccupiedByOther) take a shared_lock per call; a path-solve window holds one shared lock for all its reads.
    mutable std::shared_mutex m_ReservationMutex;
    std::atomic<uint32> m_TopologyVersion{0};
    mutable std::atomic<uint32> m_PathSolveWindows{0};

    // Each cell's region, labelled by View() while m_RegionsCurrent is false; SetCellBlocked and SetCellLocalHeight
    // clear it, outside path-solve windows. Views read the flag (acquire) and the labels with no lock; the labelling
    // holds m_RegionsMutex, taken only inside a window after its reservation lock, and sets the flag (release) at the end.
    mutable std::vector<uint32> m_Regions;
    // The sets the labelling joins the cells in; only the labelling reads them, under m_RegionsMutex.
    mutable DisjointSets m_RegionSets;
    mutable std::mutex m_RegionsMutex;
    mutable std::atomic<bool> m_RegionsCurrent{false};

    void AssertNoPathSolveWindow() const;
    // Labels m_Regions when m_RegionsCurrent is false.
    void LabelRegionsIfStale() const;
    // The cell list of an agent that has none: a kept node when one is free, else a new node.
    // Call with m_ReservationMutex held for writing.
    AgentCellsMap::iterator AddAgentCells(uint32 agentId);
    // Takes the agent's node out of m_AgentCells and keeps it with an empty list.
    // Call with m_ReservationMutex held for writing.
    void ReleaseAgentCells(AgentCellsMap::iterator agentCells);
};

} // namespace GameEngine::Pathfinding
