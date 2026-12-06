#include "Assets/HlodClustering.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>

namespace GameEngine {
namespace Hlod {

namespace {

// floor() into an int32 cell index, in double. std::floor keeps negative
// coordinates single-owner (e.g. -0.1 → cell -1, not 0) so cells tile world space
// without a seam at the origin.
int32 FloorToCell(double coord, double origin, double cellSize) {
    return static_cast<int32>(std::floor((coord - origin) / cellSize));
}

// The point of the cell interval [lo, lo + size) nearest the origin, on one axis.
double NearestToOrigin(int32 cell, double origin, double cellSize) {
    const double lo = origin + static_cast<double>(cell) * cellSize;
    return std::clamp(0.0, lo, lo + cellSize);
}

// The cluster anchor of a cell: FrameAnchor of the cell's point nearest the origin,
// in whole sectors. A FrameAnchor axis is 0 or a sector origin, so the division is exact.
Mathematics::Vector3Int CellAnchorSector(const CellCoord& cell, const GridConfig& config) {
    const double cellSize = config.CellSize;
    const Mathematics::WorldPosition nearest{NearestToOrigin(cell.X, config.GridOrigin.X, cellSize),
                                             NearestToOrigin(cell.Y, config.GridOrigin.Y, cellSize),
                                             NearestToOrigin(cell.Z, config.GridOrigin.Z, cellSize)};
    const Mathematics::WorldPosition anchor = nearest.FrameAnchor();
    return Mathematics::Vector3Int(static_cast<int32>(anchor.X / Mathematics::kWorldSectorSize),
                                   static_cast<int32>(anchor.Y / Mathematics::kWorldSectorSize),
                                   static_cast<int32>(anchor.Z / Mathematics::kWorldSectorSize));
}

Mathematics::AABB MemberFrameBounds(const MemberInput& member, const Mathematics::WorldPosition& anchor) {
    return member.LocalBounds.TransformToAABB(MemberFrameMatrix(member, anchor).Data());
}

} // namespace

Mathematics::Matrix4x4 MemberFrameMatrix(const MemberInput& member, const Mathematics::WorldPosition& anchor) {
    return Mathematics::Matrix4x4::FromBasis(member.Basis, member.Position - anchor);
}

ClusterTable BuildClusters(std::span<const MemberInput> members, const GridConfig& config) {
    ClusterTable table;
    if (config.CellSize <= 0.0f)
        return table;

    // Ordered map so cluster emission is deterministic ((cell, layers) ascending)
    // regardless of member order; member indices land ascending because members
    // are visited in index order.
    std::map<std::pair<CellCoord, uint32>, std::vector<uint32>> cells;

    for (uint32 i = 0; i < static_cast<uint32>(members.size()); ++i) {
        const MemberInput& m = members[i];
        const Mathematics::WorldPosition ownAnchor = m.Position.FrameAnchor();
        const Mathematics::AABB bounds = MemberFrameBounds(m, ownAnchor);

        const Mathematics::Vector3 extent = bounds.max - bounds.min;
        if (extent.x > config.CellSize || extent.y > config.CellSize || extent.z > config.CellSize) {
            // Larger than one cell: single-owner-by-center would give it a
            // misleading footprint, and merging it risks double geometry across
            // an abutting cell. Draw it directly (caller warns).
            table.OversizedMembers.push_back(i);
            continue;
        }

        const Mathematics::WorldPosition center = ownAnchor + (bounds.min + bounds.max) * 0.5f;
        const CellCoord cell{FloorToCell(center.X, config.GridOrigin.X, config.CellSize),
                             FloorToCell(center.Y, config.GridOrigin.Y, config.CellSize),
                             FloorToCell(center.Z, config.GridOrigin.Z, config.CellSize)};
        cells[{cell, m.RenderLayers.Bits}].push_back(i);
    }

    table.Clusters.reserve(cells.size());
    for (auto& [key, memberIndices] : cells) {
        Cluster cluster;
        cluster.Cell = key.first;
        cluster.AnchorSector = CellAnchorSector(cluster.Cell, config);
        cluster.RenderLayers = Rendering::RenderLayerMask{key.second};
        cluster.MemberIndices = std::move(memberIndices);

        const Mathematics::WorldPosition anchor =
            Mathematics::WorldPosition::FromSector(cluster.AnchorSector, Mathematics::Vector3{});
        Mathematics::AABB bounds = Mathematics::AABB::Empty();
        for (uint32 mi : cluster.MemberIndices)
            bounds.Expand(MemberFrameBounds(members[mi], anchor));

        cluster.BoundsMin = bounds.min;
        cluster.BoundsMax = bounds.max;
        cluster.SphereCenter = (bounds.min + bounds.max) * 0.5f;
        const Mathematics::Vector3 half = (bounds.max - bounds.min) * 0.5f;
        cluster.SphereRadius = std::sqrt(half.x * half.x + half.y * half.y + half.z * half.z);
        table.Clusters.push_back(std::move(cluster));
    }

    return table;
}

} // namespace Hlod
} // namespace GameEngine
