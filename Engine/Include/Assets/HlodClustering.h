#pragma once

// HLOD offline clustering (design v0.2 §3.1). Pure, engine-agnostic: it consumes
// a set of eligible static members (identity + exact world pose already resolved
// from the ECS scene) and a grid config, and partitions them single-owner-by-AABB-
// center into world-space grid cells. No ECS, no GPU, no I/O — so it is exercised
// entirely by unit tests. Membership is deterministic for a given member set +
// config (cell-coord order, then ascending member index) so a re-bake of an
// unchanged scene reproduces the same cluster table.
//
// Each cluster builds in the frame of an anchor (WorldPosition::FrameAnchor): its
// 32-bit values are offsets from the anchor, so they stay small at any distance.

#include "AssetCore/GUID.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/RenderLayerMask.h"
#include "Types/Types.h"

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine {
namespace Hlod {

// Per-volume grid + admission configuration, resolved from an HLODVolume
// component (Components/Rendering/HLODVolume.h). Kept as a plain value so the
// clustering + bake pipeline never depends on the ECS component type.
struct GridConfig {
    float    CellSize = 64.0f;          // world units per cell edge
    Mathematics::WorldPosition GridOrigin; // world position of the cell lattice's corner
    float    MaxInstancingRatio = 4.0f; // benefit gate: exclude cells with r above this
    uint32   MinMembers = 8u;           // clusters below this are not proxied
    uint64   VbBudgetBytes = 64ull * 1024ull * 1024ull; // resident-proxy-VB cap
};

// One eligible member's clustering + bake-key inputs. Identity is a STABLE GUID
// (entity/asset), never a runtime slot index (design §3.3 / F6). The C3 bake-key
// fields (material GUID, mesh handle key, content hash, chosen LOD) travel with
// the member so a later material/mesh reassignment perturbs the cluster key.
struct MemberInput {
    GUID     StableId;                // entity/asset stable GUID
    uint64   MeshContentHash = 0;     // member source geometry content hash (C3)
    GUID     MaterialGuid;            // resolved material GUID (C3)
    uint64   MeshHandleKey = 0;       // mesh handle / submesh selector fold (C3)
    Mathematics::WorldPosition Position;   // exact world position of the member's pivot
    Mathematics::Matrix3x3 Basis;          // rotation times scale, column-major
    Mathematics::BoundingBox LocalBounds;  // bounds in the member's local space
    uint32   VertexCount = 0u;        // baked verts: chosen level's own block, else LOD0 (VB budget)
    uint32   ChosenLod = 0u;          // coarsest configured LOD index baked into the proxy
    bool     CastsShadow = true;      // for the caster-saving benefit term
    Rendering::RenderLayerMask RenderLayers; // the views that draw the member; a cluster never mixes layers
};

// Integer cell coordinate. floor((center - origin) / cellSize) per axis.
struct CellCoord {
    int32 X = 0;
    int32 Y = 0;
    int32 Z = 0;

    bool operator==(const CellCoord& o) const { return X == o.X && Y == o.Y && Z == o.Z; }
    // Lexicographic ordering for deterministic cluster emission.
    bool operator<(const CellCoord& o) const {
        if (X != o.X) return X < o.X;
        if (Y != o.Y) return Y < o.Y;
        return Z < o.Z;
    }
};

// One grid cell with at least one owned member. Spatial fields are the union of
// member AABBs in the cluster's frame; the bounding sphere (center + radius) feeds
// the runtime screen-coverage switch. The world position of a frame value is
// FromSector(AnchorSector, value).
struct Cluster {
    CellCoord Cell;
    Mathematics::Vector3Int AnchorSector;  // the frame's anchor, in whole sectors
    Mathematics::Vector3 BoundsMin;        // frame meters
    Mathematics::Vector3 BoundsMax;        // frame meters
    Mathematics::Vector3 SphereCenter;     // frame meters; the proxy's origin
    float     SphereRadius = 0.0f;
    Rendering::RenderLayerMask RenderLayers; // every member's layers, so the proxy draws in the same views
    std::vector<uint32> MemberIndices; // indices into the BuildClusters member span, ascending
};

// Output of clustering: the owned clusters (in ascending (cell, layers) order) plus
// the members that were excluded because their world AABB exceeds one cell on
// some axis (drawn directly; the caller logs a warning per the design).
struct ClusterTable {
    std::vector<Cluster> Clusters;
    std::vector<uint32>  OversizedMembers; // indices into the member span
};

// Partition `members` into grid cells and render layers: members in one cell on
// different layers land in different clusters, so a proxy never draws a member in
// a view that does not draw it. Single-owner by the exact AABB center, in double;
// members larger than one cell are moved to OversizedMembers. A cluster's anchor
// is the FrameAnchor of its cell's point nearest the origin, so every member whose
// cell reaches within kNearOriginFrameMeters keeps its 32-bit world values.
// Clusters are emitted in ascending (cell, layers) order, deterministic for a
// fixed (members, config). A zero/negative CellSize yields an empty table.
ClusterTable BuildClusters(std::span<const MemberInput> members, const GridConfig& config);

/// The member's pose in the frame of `anchor`: its basis with the translation
/// float(Position - anchor), rounded once. With the anchor 0 it is the 32-bit world
/// matrix. The bake and the live reconcile both build the matrix here.
Mathematics::Matrix4x4 MemberFrameMatrix(const MemberInput& member, const Mathematics::WorldPosition& anchor);

} // namespace Hlod
} // namespace GameEngine
