#pragma once

// Test-only seams onto GIStaticSetTracker, GITraceSceneService, DDGITraceFrame,
// DDGISceneService, and DDGIProbeFeature. Friended by those classes.

#include "DDGIProbeFeatureTestAccess.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/DDGITraceFrame.h"
#include "Engine/Rendering/GIStaticSetTracker.h"
#include "Engine/Rendering/GITerrainBlasRings.h"
#include "Engine/Rendering/GITraceSceneService.h"
#include "Rendering/Core/GPUScene.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{

struct DDGITraceFrameTestAccess
{
    static bool HasConfirmedSector(const DDGITraceFrame& frame) { return frame.m_HasConfirmed; }
    static bool HasPendingSector(const DDGITraceFrame& frame) { return frame.m_HasPending; }
    static Mathematics::Vector3Int ConfirmedSector(const DDGITraceFrame& frame) { return frame.m_ConfirmedSector; }
};

struct DDGISceneServiceTestAccess
{
    static const DDGITraceFrame& GetTraceFrame(const DDGISceneService& service) { return service.m_TraceFrame; }
};

struct GIStaticSetTrackerTestAccess
{
    static GIStaticSetTracker::Class GetSlotClass(const GIStaticSetTracker& tracker, uint32_t slotIndex)
    {
        return tracker.GetSlotClass(slotIndex);
    }
    static std::vector<GIChangeBox> GetRecentChangeBoxes(const GIStaticSetTracker& tracker, uint64_t sinceFrame)
    {
        return tracker.GetRecentChangeBoxes(sinceFrame);
    }
    static bool SegmentCrossesNewerBox(const GIStaticSetTracker& tracker, const Mathematics::WorldPosition& p0,
                                       const Mathematics::WorldPosition& p1, uint64_t sinceFrame)
    {
        return tracker.SegmentCrossesNewerBox(p0, p1, sinceFrame);
    }
    static bool PointInsideNewerBox(const GIStaticSetTracker& tracker, const Mathematics::WorldPosition& pointWS,
                                    uint64_t sinceFrame)
    {
        return tracker.PointInsideNewerBox(pointWS, sinceFrame);
    }
    static bool ContainsPoint(const GIChangeBox& box, const Mathematics::WorldPosition& pointWS)
    {
        return box.ContainsPoint(pointWS);
    }
    static bool IntersectsSegment(const GIChangeBox& box, const Mathematics::WorldPosition& p0,
                                  const Mathematics::WorldPosition& p1)
    {
        return box.IntersectsSegment(p0, p1);
    }
    static uint32_t GetCellGeneration(const GIStaticSetTracker& tracker, const Mathematics::WorldPosition& posWS)
    {
        return tracker.GetCellGeneration(posWS);
    }
    static bool IsRegionStale(const GIStaticSetTracker& tracker, const Mathematics::WorldPosition& posWS,
                              uint32_t recordedGeneration)
    {
        return tracker.IsRegionStale(posWS, recordedGeneration);
    }
    static void BumpRegion(GIStaticSetTracker& tracker, const GIChangeBox& boundsWS)
    {
        tracker.BumpRegion(boundsWS);
    }
    static void OnHeightPageArrived(GIStaticSetTracker& tracker, const GIChangeBox& pageBoundsWS)
    {
        tracker.OnHeightPageArrived(pageBoundsWS);
    }
    static uint32_t CountAffectedProbes(const GIChangeBox& changeBox, const Mathematics::WorldPosition& gridMinWS,
                                        const Mathematics::Vector3& gridSpacing,
                                        const Mathematics::Vector3Int& probeCount)
    {
        return GIStaticSetTracker::CountAffectedProbes(changeBox, gridMinWS, gridSpacing, probeCount);
    }
    static uint64_t TotalChangeBoxesEmitted(const GIStaticSetTracker& tracker)
    {
        return tracker.m_TotalChangeBoxesEmitted;
    }
    static uint32_t FrameChangeBoxCount(const GIStaticSetTracker& tracker) { return tracker.m_FrameChangeBoxCount; }
    static uint64_t StreamingGridBumps(const GIStaticSetTracker& tracker) { return tracker.m_StreamingGridBumps; }
    static uint32_t GlobalGeneration(const GIStaticSetTracker& tracker) { return tracker.m_GlobalGeneration; }
    static size_t GenerationGridCellCount(const GIStaticSetTracker& tracker) { return tracker.m_GenerationGrid.Size(); }
    static void SetGenerationCell(GIStaticSetTracker& tracker, const Mathematics::Vector3Int& cell,
                                  uint32_t generation)
    {
        tracker.m_GenerationGrid.GetOrInsert(cell) = generation;
    }
    static uint64_t FastPathTickCount(const GIStaticSetTracker& tracker) { return tracker.m_FastPathTickCount; }
    static uint32_t ActiveRigidMoverCount(const GIStaticSetTracker& tracker)
    {
        return static_cast<uint32_t>(tracker.m_ActiveMovers.size());
    }
    static uint32_t LastTickVisitedSlotCount(const GIStaticSetTracker& tracker)
    {
        return tracker.m_LastTickVisitedSlotCount;
    }
    static uint64_t UpdateCount(const GIStaticSetTracker& tracker) { return tracker.m_UpdateCount; }
};

struct GITraceSceneServiceTestAccess
{
    static bool IsViewpointAliasingPrimary(const GITraceSceneService& service, uint32_t viewpointIndex)
    {
        return service.IsViewpointAliasingPrimary(viewpointIndex);
    }
    static const DDGITraceFrame& GetTraceFrame(const GITraceSceneService& service, uint32_t viewpointIndex = 0u)
    {
        return service.GetTraceFrame(viewpointIndex);
    }
    static uint32_t GetBuiltInstanceCount(const GITraceSceneService& service, uint32_t viewpointIndex = 0u)
    {
        return service.GetBuiltInstanceCount(viewpointIndex);
    }
    static Mathematics::Vector3Int GetAnchorSector(const GITraceSceneService& service, uint32_t viewpointIndex = 0u)
    {
        return service.GetAnchorSector(viewpointIndex);
    }
    static size_t GetRetiredStagingBufferCount(const GITraceSceneService& service, uint32_t viewpointIndex = 0u)
    {
        return service.GetRetiredStagingBufferCount(viewpointIndex);
    }
    static void BuildTlasInstances(const GITraceSceneService& service,
                                   std::span<const Rendering::GPUInstance> instances,
                                   std::span<const DDGISkinnedGeometry::SkinnedTlasRow> skinnedRows,
                                   const Mathematics::Vector3Int& anchorSector,
                                   std::vector<Rendering::TlasInstanceData>& outRows,
                                   std::span<const Rendering::TlasInstanceData> extraTerrainRows = {})
    {
        service.BuildTlasInstances(instances, skinnedRows, extraTerrainRows, anchorSector, outRows);
    }
};

struct GITerrainBlasRingsTestAccess
{
    struct ActiveTileInfo
    {
        uint32_t RingIndex = 0u;
        uint32_t SlotIndex = 0u;
        int64_t TileX = 0;
        int64_t TileZ = 0;
        double CellSizeMeters = 0.0;
        bool Ready = false;
        bool Compacted = false;
    };

    static uint32_t GetReadyTileCount(const GITerrainBlasRings& rings) { return rings.m_ReadyTileCount; }
    static uint32_t GetCompactedTileCount(const GITerrainBlasRings& rings) { return rings.m_CompactedTileCount; }
    static uint64_t GetCompactedBlasBytes(const GITerrainBlasRings& rings) { return rings.m_CompactedTerrainBlasBytes; }
    static uint64_t GetUncompactedBlasBytes(const GITerrainBlasRings& rings)
    {
        return rings.m_UncompactedTerrainBlasBytes;
    }
    static uint64_t GetLastUncompactedTileBytes(const GITerrainBlasRings& rings)
    {
        return rings.m_LastUncompactedTileBytes;
    }
    static uint64_t GetLastCompactedTileBytes(const GITerrainBlasRings& rings)
    {
        return rings.m_LastCompactedTileBytes;
    }
    static uint64_t GetTotalBlasCreateCount(const GITerrainBlasRings& rings) { return rings.m_TotalBlasCreates; }
    static uint64_t GetTotalBlasDestroyCount(const GITerrainBlasRings& rings) { return rings.m_TotalBlasDestroys; }
    static uint64_t GetTotalTileBuildCount(const GITerrainBlasRings& rings) { return rings.m_TotalTileBuilds; }
    static GITerrainTileCellRect ComputeTileCellRect(double tileMinX, double tileMinZ, double cellSize,
                                                     const GITerrainFootprintBounds& footprint)
    {
        return GITerrainBlasRings::ComputeTileCellRect(tileMinX, tileMinZ, cellSize, footprint);
    }
    static void InvalidateWorldRect(GITerrainBlasRings& rings, double minX, double minZ, double maxX, double maxZ)
    {
        rings.InvalidateWorldRect(minX, minZ, maxX, maxZ);
    }
    static void InvalidateAll(GITerrainBlasRings& rings) { rings.InvalidateAll(); }
    static uint32_t GetInFlightCompactionCount(const GITerrainBlasRings& rings)
    {
        return rings.CountInFlightCompactions();
    }
    static uint32_t CountPendingHoleTiles(const GITerrainBlasRings& rings) { return rings.CountPendingHoleTiles(); }
    static uint64_t ComputeEffectiveTerrainBlasBytes(const GITerrainBlasRings& rings)
    {
        return rings.ComputeEffectiveTerrainBlasBytes();
    }
    static uint64_t GetPendingDestroyedBlasBytes(const GITerrainBlasRings& rings)
    {
        return rings.m_PendingDestroyedBlasBytes;
    }
    static bool HasQueuedBuilds(const GITerrainBlasRings& rings) { return rings.HasQueuedTileBuilds(); }
    static bool IsRing0ShiftPending(const GITerrainBlasRings& rings) { return rings.IsRing0ShiftPending(); }
    static void SetMemoryCapBytes(GITerrainBlasRings& rings, uint64_t capBytes) { rings.m_MemoryCapBytes = capBytes; }
    static void SetBackendOverride(GITerrainBlasRings& rings, Rendering::IAccelerationStructureBackend* backend)
    {
        rings.m_TestBackendOverride = backend;
    }
    static size_t GetRetiredBufferCount(const GITerrainBlasRings& rings) { return rings.m_RetiredBuffers.size(); }
    static void GetRingBaseCoords(const GITerrainBlasRings& rings, uint32_t ringIndex, int64_t& outBaseX,
                                  int64_t& outBaseZ)
    {
        outBaseX = (ringIndex == 0u) ? rings.m_Ring0BaseX : rings.m_Ring1BaseX;
        outBaseZ = (ringIndex == 0u) ? rings.m_Ring0BaseZ : rings.m_Ring1BaseZ;
    }
    static uint8_t GetTileStitchEdgeMask(const GITerrainBlasRings& rings, uint32_t ringIndex, int64_t tileX,
                                         int64_t tileZ)
    {
        if (ringIndex >= GITerrainBlasRings::kRingCount)
            return 0u;
        for (const auto& slot : rings.m_Rings[ringIndex])
        {
            if (slot.Desired && slot.TileX == tileX && slot.TileZ == tileZ)
                return slot.StitchEdgeMask;
        }
        return 0u;
    }

    static uint32_t GetAllocatedStagingSlotCount(const GITerrainBlasRings& rings)
    {
        uint32_t count = 0u;
        for (const auto& s : rings.m_StagingSlots)
        {
            if (s.Ring.GetBuffer().IsValid())
                ++count;
        }
        return count;
    }

    static std::vector<ActiveTileInfo> GetDesiredTiles(const GITerrainBlasRings& rings)
    {
        std::vector<ActiveTileInfo> out;
        for (uint32_t r = 0u; r < GITerrainBlasRings::kRingCount; ++r)
        {
            for (uint32_t s = 0u; s < GITerrainBlasRings::kRingSlotsPerRing; ++s)
            {
                const auto& slot = rings.m_Rings[r][s];
                if (!slot.Desired)
                    continue;
                ActiveTileInfo info{};
                info.RingIndex = r;
                info.SlotIndex = s;
                info.TileX = slot.TileX;
                info.TileZ = slot.TileZ;
                info.CellSizeMeters = slot.CellSizeMeters;
                info.Ready = (slot.State == GITerrainBlasRings::TileState::Ready);
                info.Compacted = slot.IsCompacted;
                out.push_back(info);
            }
        }
        return out;
    }
};

}  // namespace GameEngine::Engine::Renderer

namespace GameEngine::Rendering
{

struct GPUSceneTestAccess
{
    static size_t ChangedSlotLogCapacity(const GPUScene& scene) { return scene.m_ChangedSlotLog.capacity(); }
    static size_t InstanceRowCapacity(const GPUScene& scene) { return scene.m_Instances.capacity(); }

    // The world box from a read of every live row: the union of each row's sphere box.
    static Mathematics::AABB RescanWorldBounds(const GPUScene& scene)
    {
        Mathematics::AABB box = Mathematics::AABB::Empty();
        for (uint32_t i = 0; i < scene.m_Instances.size(); ++i)
        {
            const GPUInstance& row = scene.m_Instances[i];
            if (scene.m_FreeInstanceSlots.IsSet(i) || row.boundingRadius <= 0.0f)
                continue;
            const Vector3 center =
                SectorLocalPointRelativeTo(row.boundingCenter, row.sectorPacked[0], row.sectorPacked[1], {0, 0, 0});
            const float radius = row.boundingRadius;
            box.Expand(Vector3{center.x - radius, center.y - radius, center.z - radius});
            box.Expand(Vector3{center.x + radius, center.y + radius, center.z + radius});
        }
        return box;
    }
};

}  // namespace GameEngine::Rendering
