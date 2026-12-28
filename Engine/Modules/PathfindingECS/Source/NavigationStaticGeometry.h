#pragma once

#include "Mathematics/Geometry.h"
#include "Mathematics/WorldPosition.h"
#include "NavigationTriangles.h"
#include "PathfindingECS/Navigation.h"
#include "Types/Types.h"

#include <atomic>
#include <cstddef>
#include <span>
#include <vector>

namespace GameEngine::Memory
{
class ScratchScope;
} // namespace GameEngine::Memory

namespace JobSystem
{
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine::PathfindingECS
{

struct NavigationBounds;
struct NavigationGeometrySources;

// The static geometry a surface bakes besides the terrain: the collider shapes of Static bodies and the
// meshes that the NavigationSource policy admits (Components/Navigation/NavigationSource.h). Every vertex
// and box is an offset in meters from Origin. Tile jobs share the built geometry read-only.
struct NavigationStaticGeometry
{
    // One shape or mesh: a run of Triangles.Indices, its box and the entity it came from. Its indices
    // read only its own run of Triangles.Vertices.
    struct Item
    {
        uint32 FirstIndex = 0;
        uint32 IndexCount = 0;
        Mathematics::AABB Bounds = Mathematics::AABB::Empty();
        Navigation::BakeSource Source;
        // True for closed solid colliders (box, sphere, capsule) whose interior is carved out.
        bool SolidVolume = false;

        // The only mutable field. Tile jobs share this value through atomic_ref after the snapshot is built.
        alignas(std::atomic_ref<uint64>::required_alignment) mutable uint64 CachedPositionHash = 0;

        // True when the box touches the XZ rectangle, which is in the geometry's frame.
        bool OverlapsXZ(float32 minX, float32 minZ, float32 maxX, float32 maxZ) const;
    };

    Mathematics::WorldPosition Origin;
    NavigationTriangles Triangles;
    std::vector<Item> Items;
    Mathematics::AABB Bounds = Mathematics::AABB::Empty();
    // True when at least one item in Items has SolidVolume set.
    bool HasSolidVolumes = false;

    // Appends the triangles of every item whose box touches the XZ rectangle to `out`. Each list of
    // `out` grows at most once.
    void AppendOverlapping(float32 minX, float32 minZ, float32 maxX, float32 maxZ, NavigationTriangles& out) const;
    // Returns indices into Items for every SolidVolume item touching the XZ rectangle, backed by `scratch`.
    std::span<const uint32> CollectOverlappingSolidItems(float32 minX, float32 minZ, float32 maxX, float32 maxZ,
                                                         Memory::ScratchScope& scratch) const;
    // A hash of the triangles of every item whose box touches the XZ rectangle, the same whatever
    // order the items were gathered in: each item's vertex positions are hashed in its own order,
    // then the item hashes are sorted and hashed together.
    uint64 HashOverlapping(float32 minX, float32 minZ, float32 maxX, float32 maxZ) const;
    // True when `item`'s box touches the XZ rectangle of `bounds`.
    bool Overlaps(const Item& item, const NavigationBounds& bounds) const;
    // True when some item's box touches the XZ rectangle of `bounds`.
    bool HasItemInside(const NavigationBounds& bounds) const;

  private:
    friend struct NavigationStaticGeometryTestAccess;
    friend NavigationStaticGeometry BuildNavigationStaticGeometry(const NavigationGeometrySources& sources,
                                                                  const Mathematics::WorldPosition& origin,
                                                                  JobSystem::WorkStealingThreadPool* pool,
                                                                  const std::atomic<bool>* cancelled);

    // 2D XZ grid over Bounds: cell offsets, then the items of each cell; items spanning many cells stay in LargeItems.
    struct SpatialIndex
    {
        struct CellRange
        {
            uint32 FirstX = 0;
            uint32 LastX = 0;
            uint32 FirstZ = 0;
            uint32 LastZ = 0;

            uint64 CellCount() const
            {
                return static_cast<uint64>(LastX - FirstX + 1) * (LastZ - FirstZ + 1);
            }
        };

        size_t IndexedItemCount = 0;
        float32 OriginX = 0.0f;
        float32 OriginZ = 0.0f;
        float32 InverseCellSizeX = 0.0f;
        float32 InverseCellSizeZ = 0.0f;
        uint32 CellsX = 0;
        uint32 CellsZ = 0;
        std::vector<uint32> CellOffsets;
        std::vector<uint32> CellItems;
        std::vector<uint32> LargeItems;

        CellRange CellRangeFor(float32 minX, float32 minZ, float32 maxX, float32 maxZ) const;
    };

    void BuildSpatialIndex();
    std::span<uint32> CollectOverlappingItems(float32 minX, float32 minZ, float32 maxX, float32 maxZ,
                                              Memory::ScratchScope& scratch) const;
    struct QueryCounters
    {
        uint64 BoundsTests = 0;
        uint64 PositionsHashed = 0;
    };
    static thread_local QueryCounters* s_QueryCounters;
    static void SetQueryCounters(QueryCounters* counters);

    SpatialIndex m_SpatialIndex;
};

} // namespace GameEngine::PathfindingECS
