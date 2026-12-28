#pragma once

#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/IRenderFeature.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/BufferRing.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Handle.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace GameEngine::Rendering::RenderGraph
{
class RGContext;
class RGFrame;
}

namespace GameEngine::Engine::Renderer
{

class SceneAccelerationStructureService;

/// Planar world XZ footprint bounds of an authored terrain; tiles outside are skipped without ghost geometry.
struct GITerrainFootprintBounds
{
    double MinX = 0.0;
    double MinZ = 0.0;
    double MaxX = 0.0;
    double MaxZ = 0.0;
    bool Valid = false;

    bool operator==(const GITerrainFootprintBounds&) const = default;
};

/// Planar world XZ invalidation rectangle in meters.
struct GITerrainWorldRect
{
    double MinX = 0.0;
    double MinZ = 0.0;
    double MaxX = 0.0;
    double MaxZ = 0.0;
};

/// Cells [MinX, MaxX) x [MinZ, MaxZ) of a terrain tile's grid that have an area once its vertices are clamped to the
/// terrain's footprint; the cells outside it collapse onto the terrain's edge.
struct GITerrainTileCellRect
{
    uint32_t MinX = 0u;
    uint32_t MinZ = 0u;
    uint32_t MaxX = 0u;
    uint32_t MaxZ = 0u;

    bool IsEmpty() const { return MinX >= MaxX || MinZ >= MaxZ; }
    bool operator==(const GITerrainTileCellRect&) const = default;
};

/// 2-ring toroidal terrain BLAS manager feeding GITraceSceneService under kGITraceMaskTerrain.
/// Consumer-pull gated: allocates 0 B and declares 0 passes until claimed.
class GITerrainBlasRings final : public IRenderFeature
{
  public:
    static constexpr uint32_t kTileCellsPerSide = 128u;
    static constexpr uint32_t kTileVertsPerSide = kTileCellsPerSide + 1u;
    static constexpr uint32_t kTileVertexCount = kTileVertsPerSide * kTileVertsPerSide;
    static constexpr uint32_t kTileTriangleCount = kTileCellsPerSide * kTileCellsPerSide * 2u;
    static constexpr uint32_t kTileIndexCount = kTileTriangleCount * 3u;
    static constexpr uint64_t kTileVertexBufferBytes =
        static_cast<uint64_t>(kTileVertexCount) * sizeof(Mathematics::Vector3);
    static constexpr uint64_t kTileIndexBufferBytes = static_cast<uint64_t>(kTileIndexCount) * sizeof(uint16_t);
    static constexpr uint32_t kRingGridSide = 4u;
    static constexpr uint32_t kRingSlotsPerRing = kRingGridSide * kRingGridSide;
    static constexpr uint32_t kRingCount = 2u;
    static constexpr uint32_t kRing0TileCount = 16u;
    static constexpr uint32_t kRing1OuterTileCount = 12u;
    static constexpr uint32_t kMaxTiles = kRing0TileCount + kRing1OuterTileCount;
    static constexpr uint32_t kMaxStagingSlots = 4u;
    static constexpr uint32_t kMaxCompactionsInFlight = 4u;
    static constexpr double kScrollHysteresisRatio = 0.65;
    static constexpr uint64_t kMemoryCapBytes = 48ull * 1024ull * 1024ull;

    static_assert(sizeof(Mathematics::Vector3) == 12u, "Terrain BLAS staging vertices must stay tightly packed float3");
    static_assert(kTileVertexCount <= 0xFFFFu, "Terrain tile vertex count must fit uint16_t shared index buffer");

    /// World-space height sampler at (worldX, worldZ) in meters; returns world Y height in meters (NaN = unsampled).
    using HeightSamplerFn = double (*)(double worldX, double worldZ, void* userData);
    /// Optional hook called once before sampling queued tiles in a Tick (returns false to skip builds this tick).
    using PrepareSampleFn = bool (*)(void* userData);

    struct TickDesc
    {
        Mathematics::WorldPosition AnchorPositionWS{};
        Mathematics::Vector3Int AnchorSector{};
        GITerrainFootprintBounds FootprintBounds{};
        float BaseCellSizeMeters = 1.0f;
        uint32_t MaxBuildsPerFrame = kMaxStagingSlots;
        PrepareSampleFn PrepareSample = nullptr;
        HeightSamplerFn SampleHeight = nullptr;
        void* SampleUserData = nullptr;
        bool InvalidateAllTiles = false;
        std::span<const GITerrainWorldRect> DirtyWorldRects{};
    };

    GITerrainBlasRings();
    ~GITerrainBlasRings() override;
    GITerrainBlasRings(const GITerrainBlasRings&) = delete;
    GITerrainBlasRings& operator=(const GITerrainBlasRings&) = delete;

    bool Initialize(Rendering::IDevice* device, SceneAccelerationStructureService* sceneAS);
    bool IsInitialized() const { return m_Device != nullptr; }

    /// Destroys all live terrain BLASes, staging VBs, and the shared index buffer.
    void Shutdown();

    /// Drops dead device handles after an in-place device rebuild so the next claimed tick rebuilds cleanly.
    void OnDeviceRebuilt(Rendering::IDevice* device) override;

    /// Latches the GPU sync token onto staging and retired buffers recorded into `frame`.
    void OnFrameSubmittedRG(Rendering::RenderGraph::RGFrame& frame,
                            const Rendering::IDevice::GpuSyncToken& token) override;

    /// Clears pending frame pointers when a frame stream retires before submit.
    void OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame) override;

    /// Claims or releases terrain BLAS ring upkeep; keep claimed only while a trace-scene TLAS channel is held.
    void SetClaimed(bool claimed);
    bool IsClaimed() const { return m_Claimed; }
    bool HasPendingRetiredBuffers() const { return !m_RetiredBuffers.empty(); }
    std::shared_ptr<const std::atomic<bool>> AliveToken() const { return m_Alive; }

    /// Publishes planar terrain height sampling inputs for the owner frame spine (pure data handoff).
    /// `publisherToken` must be a non-null stable owner identity; Game-view publications take priority over EditorScene.
    void PublishTerrainSource(const TickDesc& desc, const void* publisherToken, bool isGameView = false);
    /// Clears a pending published handoff when it belongs to the non-null `publisherToken`.
    void ClearPublishedTerrainSource(const void* publisherToken);
    bool HasPublishedTerrainSource() const { return m_HasPublishedSource; }

    /// Advances the last published terrain source on the owner frame spine, or drains retired buffers when unclaimed.
    bool TickPublished(Rendering::RenderGraph::RGFrame& frame);

    /// Advances build confirmations, compaction, toroidal scrolling, and schedules bounded GPU BLAS builds.
    bool Tick(Rendering::RenderGraph::RGFrame& frame, const TickDesc& desc);

    /// Ready terrain tile TLAS rows relative to GetLastAnchorSector() under kGITraceMaskTerrain.
    std::span<const Rendering::TlasInstanceData> GetTlasRows() const { return m_TlasRows; }
    bool HasLastAnchorSector() const { return m_HasLastAnchorSector; }
    Mathematics::Vector3Int GetLastAnchorSector() const { return m_LastAnchorSector; }

    uint32_t GetLiveBlasCount() const { return m_LiveBlasCount; }
    uint64_t GetTotalTerrainBlasBytes() const { return m_TotalTerrainBlasBytes; }
    uint64_t GetStagingBufferBytes() const { return m_StagingBufferBytes + m_RetiredStagingBytes; }
    uint64_t GetSharedIndexBufferBytes() const { return m_SharedIndexBufferBytes + m_RetiredIndexBytes; }

    /// Encodes a terrain tile TLAS customIndex: 0x00FF0000 | (ring << 8) | slot.
    static constexpr uint32_t EncodeTileCustomIndex(uint32_t ringIndex, uint32_t tileSlot) noexcept
    {
        return kGITerrainCustomIndexTag | ((ringIndex & 0xFFu) << 8) | (tileSlot & 0xFFu);
    }

  private:
    friend struct GITerrainBlasRingsTestAccess;

    static constexpr uint32_t kPassPayloadRingSlots = Rendering::IDevice::kMaxSupportedFramesInFlight + 2u;

    enum class TileState : uint8_t
    {
        Empty = 0,
        NeedsBuild = 1,
        BuildPending = 2,
        Ready = 3,
    };

    enum class CompactionState : uint8_t
    {
        NotStarted = 0,
        InFlight = 1,
        Done = 2,
    };

    struct TileSlot
    {
        bool Desired = false;
        bool PendingHoleEviction = false;
        bool Dirty = false;
        bool Unbuildable = false;
        uint8_t StitchEdgeMask = 0u;  // bit 0:W, bit 1:E, bit 2:S, bit 3:N
        int64_t TileX = 0;
        int64_t TileZ = 0;
        double CellSizeMeters = 0.0;
        Mathematics::Matrix4x4 SectorLocalMatrix = Mathematics::Matrix4x4::Identity();
        uint32_t SectorPacked[2] = {0u, 0u};

        TileState State = TileState::Empty;
        CompactionState Compaction = CompactionState::NotStarted;
        Rendering::AccelerationStructureHandle Blas{};
        uint64_t BlasAddress = 0u;
        uint64_t BlasBytes = 0u;
        bool IsCompacted = false;

        // Live replacement BLAS built while the current Ready BLAS continues serving rays.
        Rendering::AccelerationStructureHandle PendingReplacementBlas{};
        uint64_t PendingReplacementBlasAddress = 0u;
        uint64_t PendingReplacementBlasBytes = 0u;
        Mathematics::Matrix4x4 PendingSectorLocalMatrix = Mathematics::Matrix4x4::Identity();
        uint32_t PendingSectorPacked[2] = {0u, 0u};

        uint32_t ConfirmPayloadSlot = 0u;
        uint64_t ConfirmFrameStamp = 0u;
    };

    struct StagingSlot
    {
        Rendering::BufferRing Ring{};
        uint64_t DeviceAddress = 0u;
        // Own indices of a tile whose cells with an area do not span whole grid rows; made at first such tile.
        Rendering::BufferRing IndexRing{};
        uint64_t IndexAddress = 0u;
        bool InUse = false;
        uint64_t UsedFrame = 0u;
        const Rendering::RenderGraph::RGFrame* SubmittedFramePtr = nullptr;
        uint64_t SubmittedFrameIndex = 0u;
        uint32_t ConfirmPayloadSlot = 0u;
        uint64_t ConfirmFrameStamp = 0u;
        Rendering::IDevice::GpuSyncToken ReleaseToken{};
        bool TokenLatched = false;
    };

    struct RetiredBuffer
    {
        Rendering::BufferRing Ring{};
        uint64_t Bytes = 0u;
        bool IsIndexBuffer = false;
        uint64_t FrameStamp = 0u;
        const Rendering::RenderGraph::RGFrame* SubmittedFramePtr = nullptr;
        uint64_t SubmittedFrameIndex = 0u;
        Rendering::IDevice::GpuSyncToken ReleaseToken{};
        bool TokenLatched = false;
    };

    struct PendingDestroyedBlas
    {
        uint64_t Bytes = 0u;
        uint64_t FrameStamp = 0u;
    };

    struct QueuedTileCandidate
    {
        uint32_t RingIndex = 0u;
        uint32_t SlotIndex = 0u;
        double DistanceSq = 0.0;
        uint8_t Priority = 1u;
        bool IsReplacement = false;
    };

    struct PassPayload
    {
        Rendering::IAccelerationStructureBackend* Backend = nullptr;
        std::array<Rendering::AccelerationStructureHandle, kMaxStagingSlots> Handles{};
        std::array<Rendering::BlasTriangleGeometry, kMaxStagingSlots> Geometries{};
        uint32_t BuildCount = 0u;
        bool RecordCompaction = false;
        uint64_t FrameStamp = 0u;
        std::atomic<bool> Executed{false};
        std::atomic<bool> Cancelled{false};
    };

    static void ExecuteTerrainAsPass(PassPayload* payload, const std::shared_ptr<std::atomic<bool>>& alive,
                                     Rendering::RenderGraph::RGContext& ctx);

    /// Cells of the tile at (tileMinX, tileMinZ) whose corners the vertex fill puts apart after the footprint clamp.
    static GITerrainTileCellRect ComputeTileCellRect(double tileMinX, double tileMinZ, double cellSize,
                                                     const GITerrainFootprintBounds& footprint) noexcept;

    Rendering::IAccelerationStructureBackend* ResolveBackend() const;
    bool EnsureStagingIndexRing(StagingSlot& staging);
    void InvalidateWorldRect(double minX, double minZ, double maxX, double maxZ);
    void InvalidateAll();
    bool EnsureSharedBuffers();
    void ReleaseGpuResources(bool immediate);
    void RetireStagingRing(Rendering::BufferRing& ring, uint64_t bytes, const StagingSlot& staging, bool immediate,
                           const Rendering::IDevice::GpuSyncToken& fallbackToken);
    void DrainRetiredBuffers();
    void DrainPendingDestroyedBlas();
    void RecordDestroyedBlasBytes(uint64_t bytes);
    void ReleaseCompletedStagingSlots();
    bool WasPayloadExecuted(uint32_t payloadSlot, uint64_t frameStamp) const;
    void ConfirmExecutedBuilds(Rendering::IAccelerationStructureBackend* backend);
    void EvictSlot(Rendering::IAccelerationStructureBackend* backend, TileSlot& slot);
    void RetireCoveredRing1HoleTiles(Rendering::IAccelerationStructureBackend* backend);
    void UpdateRingWindows(Rendering::IAccelerationStructureBackend* backend,
                           const Mathematics::WorldPosition& anchorPosWS, double baseCellSize,
                           const GITerrainFootprintBounds& footprint);
    bool IsRing0ShiftPending() const noexcept;
    bool IsBlockingTrailingRing1Tile(const TileSlot& ring1Slot, int64_t targetBase0X,
                                     int64_t targetBase0Z) const noexcept;
    bool HasBlockingTrailingRing1Tile(int64_t targetBase0X, int64_t targetBase0Z) const noexcept;
    bool HasAnyBuildInFlight() const noexcept;
    void AdvanceCompactions(Rendering::IAccelerationStructureBackend* backend, uint64_t capBytes);
    void ApplyCompactedBlas(Rendering::IAccelerationStructureBackend* backend, TileSlot& slot,
                            Rendering::AccelerationStructureHandle compactedHandle, uint64_t compactedBytes);
    void BuildQueuedTiles(Rendering::IAccelerationStructureBackend* backend,
                          const Rendering::RenderGraph::RGFrame& frame, const TickDesc& desc, double baseCellSize,
                          PassPayload& payload, uint32_t payloadSlot);
    void RebuildTlasRows(const Mathematics::Vector3Int& anchorSector);
    uint32_t CountInFlightCompactions() const;
    uint32_t CountPendingHoleTiles() const;
    uint64_t ComputeEffectiveTerrainBlasBytes() const;
    bool HasQueuedTileBuilds() const;
    bool HasAnyStagingSlotInUse() const;

    Rendering::IDevice* m_Device = nullptr;
    SceneAccelerationStructureService* m_SceneAS = nullptr;
    Rendering::IAccelerationStructureBackend* m_TestBackendOverride = nullptr;
    std::shared_ptr<std::atomic<bool>> m_Alive{std::make_shared<std::atomic<bool>>(true)};
    bool m_Claimed = false;
    bool m_HasPublishedSource = false;
    const void* m_PublishedOwner = nullptr;
    bool m_PublishedIsGameView = false;
    bool m_PublishedInvalidateAll = false;
    std::vector<GITerrainWorldRect> m_PublishedDirtyRects;
    const void* m_LastTickedOwner = nullptr;
    TickDesc m_PublishedSource{};
    uint64_t m_MemoryCapBytes = kMemoryCapBytes;
    bool m_LoggedBudgetStall = false;
    bool m_Ring0HoldBudgetStalled = false;

    Rendering::BufferRing m_SharedIndexRing{};
    uint64_t m_SharedIndexBufferAddress = 0u;
    uint64_t m_SharedIndexBufferBytes = 0u;

    std::array<StagingSlot, kMaxStagingSlots> m_StagingSlots{};
    uint64_t m_StagingBufferBytes = 0u;
    std::vector<RetiredBuffer> m_RetiredBuffers;
    uint64_t m_RetiredStagingBytes = 0u;
    uint64_t m_RetiredIndexBytes = 0u;

    std::array<PassPayload, kPassPayloadRingSlots> m_PassPayloads{};

    std::array<std::array<TileSlot, kRingSlotsPerRing>, kRingCount> m_Rings{};
    bool m_HasWindow = false;
    double m_ActiveBaseCellSize = 0.0;
    GITerrainFootprintBounds m_ActiveFootprint{};
    int64_t m_Ring0BaseX = 0;
    int64_t m_Ring0BaseZ = 0;
    int64_t m_Ring1BaseX = 0;
    int64_t m_Ring1BaseZ = 0;

    std::vector<QueuedTileCandidate> m_QueuedScratch;
    std::vector<PendingDestroyedBlas> m_PendingDestroyedBlas;
    uint64_t m_PendingDestroyedBlasBytes = 0u;
    std::vector<Rendering::TlasInstanceData> m_TlasRows;
    Mathematics::Vector3Int m_LastAnchorSector{};
    bool m_HasLastAnchorSector = false;
    bool m_TlasRowsDirty = true;

    uint64_t m_FrameClock = 0u;
    uint32_t m_LiveBlasCount = 0u;
    uint32_t m_ReadyTileCount = 0u;
    uint32_t m_CompactedTileCount = 0u;
    uint64_t m_TotalTerrainBlasBytes = 0u;
    uint64_t m_CompactedTerrainBlasBytes = 0u;
    uint64_t m_UncompactedTerrainBlasBytes = 0u;
    uint64_t m_LastUncompactedTileBytes = 0u;
    uint64_t m_LastCompactedTileBytes = 0u;
    uint64_t m_TotalBlasCreates = 0u;
    uint64_t m_TotalBlasDestroys = 0u;
    uint64_t m_TotalTileBuilds = 0u;
};

}  // namespace GameEngine::Engine::Renderer
