#include "PathSmoother.h"
#include "Mathematics/Geometry.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::Pathfinding
{

namespace
{

// A segment whose Z changes by less than this runs along its row.
constexpr float32 kParallelMeters = 1.0e-9f;

// True when the segment from `from` to `to` meets the square of `center` grown to `half` on each side. The test
// is on the ground plane: the ray has no Y and the box spans Y; the ray's parameter is 1 at `to`.
bool SegmentEntersSquare(const Mathematics::Vector3& from, const Mathematics::Vector3& to, const Mathematics::Vector3& center,
                         float32 half)
{
    const Mathematics::Ray3D ray{{from.x, 0.0f, from.z}, {to.x - from.x, 0.0f, to.z - from.z}};
    const Mathematics::AABB square{{center.x - half, -half, center.z - half}, {center.x + half, half, center.z + half}};
    float32 enter = 0.0f;
    float32 leave = 0.0f;
    return Mathematics::IntersectRayAABB(ray, square, enter, leave) && enter < 1.0f;
}

// True when the cell holds a standing body of an agent other than `excludeAgentId`, live at `currentTime`.
bool HoldsAnotherStandingBody(const GridMap::ReadView& grid, uint32 cellX, uint32 cellZ, uint32 excludeAgentId,
                              float32 currentTime)
{
    const CellReservation reservation = grid.Reservation(cellX, cellZ);
    return reservation.IsActive(currentTime) && reservation.AgentId != excludeAgentId && reservation.Occupancy != 0 &&
           reservation.Standing != 0;
}

// True when the segment keeps `radius` from the square of each cell that holds another agent's standing
// body. It walks the segment's own cells: by row, the columns whose grown square the segment can reach.
bool SegmentClearOfStandingBodies(const GridMap::ReadView& grid, uint32 excludeAgentId, float32 currentTime,
                                  const Mathematics::Vector3& from, const Mathematics::Vector3& to, float32 radius)
{
    const GridSettings& settings = grid.GetSettings();
    const float32 half = 0.5f * settings.CellSize + radius;
    const Mathematics::Vector3 first = grid.CellCenter(0, 0);
    const Mathematics::Vector3 nextRow = grid.CellCenter(0, 1);
    const float32 rowSpacing = nextRow.z - first.z;
    const float32 oddRowShift = nextRow.x - first.x;
    const float32 deltaZ = to.z - from.z;
    const int32 firstRow =
        std::max(0, static_cast<int32>(std::floor((std::min(from.z, to.z) - half - first.z) / rowSpacing)));
    const int32 lastRow = std::min(static_cast<int32>(settings.Depth) - 1,
                                   static_cast<int32>(std::ceil((std::max(from.z, to.z) + half - first.z) / rowSpacing)));
    for (int32 row = firstRow; row <= lastRow; ++row)
    {
        // The stretch of the segment within `half` of the row's center line.
        const float32 centerZ = first.z + static_cast<float32>(row) * rowSpacing;
        float32 enter = 0.0f;
        float32 leave = 1.0f;
        if (std::abs(deltaZ) >= kParallelMeters)
        {
            const float32 t0 = (centerZ - half - from.z) / deltaZ;
            const float32 t1 = (centerZ + half - from.z) / deltaZ;
            enter = std::max(enter, std::min(t0, t1));
            leave = std::min(leave, std::max(t0, t1));
        }
        else if (std::abs(from.z - centerZ) >= half)
        {
            continue;
        }
        if (enter > leave)
            continue;
        const float32 enterX = from.x + (to.x - from.x) * enter;
        const float32 leaveX = from.x + (to.x - from.x) * leave;
        const float32 rowFirstX = first.x + ((row & 1) != 0 ? oddRowShift : 0.0f);
        const int32 firstColumn = std::max(
            0, static_cast<int32>(std::floor((std::min(enterX, leaveX) - half - rowFirstX) / settings.CellSize)));
        const int32 lastColumn =
            std::min(static_cast<int32>(settings.Width) - 1,
                     static_cast<int32>(std::ceil((std::max(enterX, leaveX) + half - rowFirstX) / settings.CellSize)));
        for (int32 column = firstColumn; column <= lastColumn; ++column)
        {
            const uint32 cellX = static_cast<uint32>(column);
            const uint32 cellZ = static_cast<uint32>(row);
            if (HoldsAnotherStandingBody(grid, cellX, cellZ, excludeAgentId, currentTime) &&
                SegmentEntersSquare(from, to, grid.CellCenter(cellX, cellZ), half))
                return false;
        }
    }
    return true;
}

} // namespace

uint32 PathSmoother::Smooth(const GridMap::ReadView& grid, std::vector<Mathematics::WorldPosition>& points, float32 agentRadius,
                            uint32 excludeAgentId, float32 currentTime)
{
    if (points.size() <= 2)
        return static_cast<uint32>(points.size());

    std::vector<Mathematics::WorldPosition> smoothed;
    smoothed.reserve(points.size());
    smoothed.push_back(points.front());

    uint32 anchor = 0;
    uint32 current = 1;

    while (current < static_cast<uint32>(points.size()))
    {
        uint32 farthestVisible = current;

        for (uint32 test = current + 1; test < static_cast<uint32>(points.size()); ++test)
        {
            const Mathematics::Vector3 from = grid.GetSettings().ToLocal(points[anchor]);
            const Mathematics::Vector3 to = grid.GetSettings().ToLocal(points[test]);
            if (grid.IsSegmentClear(from, to, agentRadius) && SegmentClearOfStandingBodies(grid, excludeAgentId, currentTime, from, to, agentRadius))
                farthestVisible = test;
            else
                break;
        }

        smoothed.push_back(points[farthestVisible]);
        anchor = farthestVisible;
        current = farthestVisible + 1;
    }

    // Ensure the last point is always included
    if (smoothed.back() != points.back())
    {
        smoothed.push_back(points.back());
    }

    points = std::move(smoothed);
    return static_cast<uint32>(points.size());
}

} // namespace GameEngine::Pathfinding
