#include "Engine/Rendering/GITerrainBlasRings.h"

#include "Engine/Rendering/GITraceSceneService.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Logger/Logger.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace GameEngine::Engine::Renderer
{

namespace
{

constexpr uint64_t kBufferRetireMargin = Rendering::IDevice::kMaxSupportedFramesInFlight + 1u;
constexpr uint8_t kStitchWestBit = 1u << 0;
constexpr uint8_t kStitchEastBit = 1u << 1;
constexpr uint8_t kStitchSouthBit = 1u << 2;
constexpr uint8_t kStitchNorthBit = 1u << 3;
constexpr double kMaxPackedWorldAxisMeters =
    static_cast<double>(Rendering::kSectorAxisMax) * Mathematics::kWorldSectorSize;

uint32_t ToroidalMod4(int64_t coord) noexcept
{
    const int64_t mod = coord % static_cast<int64_t>(GITerrainBlasRings::kRingGridSide);
    return static_cast<uint32_t>(mod < 0 ? (mod + static_cast<int64_t>(GITerrainBlasRings::kRingGridSide)) : mod);
}

bool IsWithinPackedSectorBounds(const Mathematics::Vector3Int& sector) noexcept
{
    return sector.x >= Rendering::kSectorAxisMin && sector.x <= Rendering::kSectorAxisMax &&
           sector.y >= Rendering::kSectorAxisMin && sector.y <= Rendering::kSectorAxisMax &&
           sector.z >= Rendering::kSectorAxisMin && sector.z <= Rendering::kSectorAxisMax;
}

bool IsWithinPackedWorldBounds(const Mathematics::WorldPosition& pos) noexcept
{
    return std::isfinite(pos.X) && std::isfinite(pos.Y) && std::isfinite(pos.Z) &&
           std::fabs(pos.X) <= kMaxPackedWorldAxisMeters && std::fabs(pos.Y) <= kMaxPackedWorldAxisMeters &&
           std::fabs(pos.Z) <= kMaxPackedWorldAxisMeters && pos.IsInSectorRange();
}

bool IsFiniteTransform(const Mathematics::Matrix4x4& matrix)
{
    const float* elements = matrix.Data();
    for (uint32_t i = 0u; i < 16u; ++i)
    {
        if (!std::isfinite(elements[i]) || std::fabs(elements[i]) >= kMaxTracedInstanceUnits)
            return false;
    }
    return true;
}

// World coordinate of grid line `line` on one tile axis, clamped to the footprint as the vertex fill writes it.
double ClampedTileLine(double tileMin, uint32_t line, double cellSize, double footprintMin, double footprintMax,
                       bool clampToFootprint) noexcept
{
    const double raw = tileMin + static_cast<double>(line) * cellSize;
    return clampToFootprint ? std::clamp(raw, footprintMin, footprintMax) : raw;
}

float TileLocalLine(double tileMin, uint32_t line, double cellSize, double footprintMin, double footprintMax,
                    bool clampToFootprint) noexcept
{
    return static_cast<float>(
        ClampedTileLine(tileMin, line, cellSize, footprintMin, footprintMax, clampToFootprint) - tileMin);
}

// Cells [outBegin, outEnd) of one tile axis whose two grid lines differ in the fp32 tile-local vertices.
void AxisCellsWithArea(double tileMin, double cellSize, double footprintMin, double footprintMax,
                       bool clampToFootprint, uint32_t& outBegin, uint32_t& outEnd) noexcept
{
    constexpr uint32_t kCells = GITerrainBlasRings::kTileCellsPerSide;
    uint32_t begin = 0u;
    while (begin < kCells &&
           TileLocalLine(tileMin, begin + 1u, cellSize, footprintMin, footprintMax, clampToFootprint) <=
               TileLocalLine(tileMin, begin, cellSize, footprintMin, footprintMax, clampToFootprint))
    {
        ++begin;
    }
    uint32_t end = kCells;
    while (end > begin &&
           TileLocalLine(tileMin, end, cellSize, footprintMin, footprintMax, clampToFootprint) <=
               TileLocalLine(tileMin, end - 1u, cellSize, footprintMin, footprintMax, clampToFootprint))
    {
        --end;
    }
    outBegin = begin;
    outEnd = end;
}

// Writes two triangles a cell, row by row, over `cells`; returns the index count.
uint32_t WriteTileCellIndices(uint16_t* indices, const GITerrainTileCellRect& cells) noexcept
{
    constexpr uint32_t kSide = GITerrainBlasRings::kTileVertsPerSide;
    uint32_t writePos = 0u;
    for (uint32_t cz = cells.MinZ; cz < cells.MaxZ; ++cz)
    {
        for (uint32_t cx = cells.MinX; cx < cells.MaxX; ++cx)
        {
            const uint16_t i00 = static_cast<uint16_t>(cz * kSide + cx);
            const uint16_t i10 = static_cast<uint16_t>(i00 + 1u);
            const uint16_t i01 = static_cast<uint16_t>(i00 + kSide);
            const uint16_t i11 = static_cast<uint16_t>(i01 + 1u);
            // Left-handed +Y up front-facing winding matching DDGIClassifyComputeTests.
            indices[writePos++] = i00;
            indices[writePos++] = i01;
            indices[writePos++] = i11;
            indices[writePos++] = i00;
            indices[writePos++] = i11;
            indices[writePos++] = i10;
        }
    }
    return writePos;
}

bool TileContainedInFootprint(double tileMinX, double tileMinZ, double tileSpan,
                              const GITerrainFootprintBounds& footprint) noexcept
{
    if (!footprint.Valid)
        return true;
    const double tileMaxX = tileMinX + tileSpan;
    const double tileMaxZ = tileMinZ + tileSpan;
    return tileMinX >= footprint.MinX && tileMaxX <= footprint.MaxX && tileMinZ >= footprint.MinZ &&
           tileMaxZ <= footprint.MaxZ;
}

uint8_t ComputeRing0StitchMask(uint32_t dx, uint32_t dz) noexcept
{
    uint8_t mask = 0u;
    if (dx == 0u)
        mask |= kStitchWestBit;
    if (dx + 1u == GITerrainBlasRings::kRingGridSide)
        mask |= kStitchEastBit;
    if (dz == 0u)
        mask |= kStitchSouthBit;
    if (dz + 1u == GITerrainBlasRings::kRingGridSide)
        mask |= kStitchNorthBit;
    return mask;
}

void ApplyRing0SeamStitch(Mathematics::Vector3* vertices, uint8_t stitchMask) noexcept
{
    if (stitchMask == 0u)
        return;
    constexpr uint32_t kSide = GITerrainBlasRings::kTileVertsPerSide;
    constexpr uint32_t kLast = kSide - 1u;

    if ((stitchMask & kStitchWestBit) != 0u)
    {
        for (uint32_t iz = 1u; iz < kLast; iz += 2u)
            vertices[iz * kSide].y = 0.5f * (vertices[(iz - 1u) * kSide].y + vertices[(iz + 1u) * kSide].y);
    }
    if ((stitchMask & kStitchEastBit) != 0u)
    {
        for (uint32_t iz = 1u; iz < kLast; iz += 2u)
            vertices[iz * kSide + kLast].y =
                0.5f * (vertices[(iz - 1u) * kSide + kLast].y + vertices[(iz + 1u) * kSide + kLast].y);
    }
    if ((stitchMask & kStitchSouthBit) != 0u)
    {
        for (uint32_t ix = 1u; ix < kLast; ix += 2u)
            vertices[ix].y = 0.5f * (vertices[ix - 1u].y + vertices[ix + 1u].y);
    }
    if ((stitchMask & kStitchNorthBit) != 0u)
    {
        for (uint32_t ix = 1u; ix < kLast; ix += 2u)
            vertices[kLast * kSide + ix].y =
                0.5f * (vertices[kLast * kSide + ix - 1u].y + vertices[kLast * kSide + ix + 1u].y);
    }
}

const char* TileBlasDebugName(uint32_t ringIndex)
{
    return (ringIndex == 0u) ? "GI.TerrainBlas.Ring0" : "GI.TerrainBlas.Ring1";
}

void SetupTerrainAsPass(Rendering::RenderGraph::RGPassBuilder& builder)
{
    builder.PreventCulling();
}

}  // namespace

void GITerrainBlasRings::ExecuteTerrainAsPass(PassPayload* payload, const std::shared_ptr<std::atomic<bool>>& alive,
                                              Rendering::RenderGraph::RGContext& ctx)
{
    if (!ctx.Cmd || !payload || !alive || !alive->load(std::memory_order_acquire) || !payload->Backend)
        return;
    if (payload->Cancelled.load(std::memory_order_acquire))
        return;
    if (payload->BuildCount > 0u)
    {
        payload->Backend->RecordPreBuildBarrier(*ctx.Cmd);
        for (uint32_t i = 0u; i < payload->BuildCount; ++i)
            payload->Backend->RecordBlasBuild(*ctx.Cmd, payload->Handles[i], payload->Geometries[i]);
    }
    if (payload->RecordCompaction)
        payload->Backend->RecordBlasCompactionWork(*ctx.Cmd);
    payload->Executed.store(true, std::memory_order_release);
}

GITerrainBlasRings::GITerrainBlasRings()
{
    m_PublishedDirtyRects.reserve(64u);
    m_TlasRows.reserve(kMaxTiles + 8u);
    m_QueuedScratch.reserve(kRingSlotsPerRing * kRingCount);
    m_PendingDestroyedBlas.reserve(128u);
}

GITerrainBlasRings::~GITerrainBlasRings()
{
    m_Alive->store(false, std::memory_order_release);
    Shutdown();
}

bool GITerrainBlasRings::Initialize(Rendering::IDevice* device, SceneAccelerationStructureService* sceneAS)
{
    if (!device)
        return false;
    m_Device = device;
    m_SceneAS = sceneAS;
    return true;
}

Rendering::IAccelerationStructureBackend* GITerrainBlasRings::ResolveBackend() const
{
    if (m_TestBackendOverride)
        return m_TestBackendOverride;
    if (m_SceneAS)
        return m_SceneAS->GetBackend();
    return m_Device ? m_Device->GetAccelerationStructureBackend() : nullptr;
}

void GITerrainBlasRings::Shutdown()
{
    ReleaseGpuResources(/*immediate=*/true);
    for (RetiredBuffer& retired : m_RetiredBuffers)
        retired.Ring.Shutdown();
    m_RetiredBuffers.clear();
    m_RetiredStagingBytes = 0u;
    m_RetiredIndexBytes = 0u;
    m_PendingDestroyedBlas.clear();
    m_PendingDestroyedBlasBytes = 0u;
    m_TlasRows.clear();
    m_QueuedScratch.clear();
    m_Claimed = false;
    m_HasPublishedSource = false;
    m_PublishedOwner = nullptr;
    m_PublishedIsGameView = false;
    m_PublishedInvalidateAll = false;
    m_PublishedDirtyRects.clear();
    m_LastTickedOwner = nullptr;
    m_PublishedSource = {};
    m_LoggedBudgetStall = false;
    m_Ring0HoldBudgetStalled = false;
    m_HasWindow = false;
    m_HasLastAnchorSector = false;
    m_TlasRowsDirty = true;
    m_ActiveBaseCellSize = 0.0;
    m_ActiveFootprint = {};
    m_LastUncompactedTileBytes = 0u;
    m_LastCompactedTileBytes = 0u;
}

void GITerrainBlasRings::OnDeviceRebuilt(Rendering::IDevice* device)
{
    // Rebuilt devices already freed all old GPU objects; forget stale handles without destroying them.
    m_Device = device;
    (void)m_SharedIndexRing.Reprovision();
    m_SharedIndexBufferAddress = 0u;
    m_SharedIndexBufferBytes = 0u;
    for (StagingSlot& staging : m_StagingSlots)
    {
        (void)staging.Ring.Reprovision();
        (void)staging.IndexRing.Reprovision();
        staging.DeviceAddress = 0u;
        staging.IndexAddress = 0u;
        staging.InUse = false;
        staging.UsedFrame = 0u;
        staging.SubmittedFramePtr = nullptr;
        staging.SubmittedFrameIndex = 0u;
        staging.ConfirmPayloadSlot = 0u;
        staging.ConfirmFrameStamp = 0u;
        staging.ReleaseToken = {};
        staging.TokenLatched = false;
    }
    m_StagingBufferBytes = 0u;
    for (RetiredBuffer& retired : m_RetiredBuffers)
        (void)retired.Ring.Reprovision();
    m_RetiredBuffers.clear();
    m_RetiredStagingBytes = 0u;
    m_RetiredIndexBytes = 0u;
    m_PendingDestroyedBlas.clear();
    m_PendingDestroyedBlasBytes = 0u;

    for (auto& ring : m_Rings)
    {
        for (TileSlot& slot : ring)
            slot = TileSlot{};
    }
    m_HasWindow = false;
    m_ActiveFootprint = {};
    m_LastTickedOwner = nullptr;
    m_LoggedBudgetStall = false;
    m_Ring0HoldBudgetStalled = false;
    m_HasLastAnchorSector = false;
    m_TlasRows.clear();
    m_TlasRowsDirty = true;
    m_LiveBlasCount = 0u;
    m_ReadyTileCount = 0u;
    m_CompactedTileCount = 0u;
    m_TotalTerrainBlasBytes = 0u;
    m_CompactedTerrainBlasBytes = 0u;
    m_UncompactedTerrainBlasBytes = 0u;
    m_LastUncompactedTileBytes = 0u;
    m_LastCompactedTileBytes = 0u;
    m_TotalBlasCreates = 0u;
    m_TotalBlasDestroys = 0u;
    m_TotalTileBuilds = 0u;
}

void GITerrainBlasRings::OnFrameSubmittedRG(Rendering::RenderGraph::RGFrame& frame,
                                            const Rendering::IDevice::GpuSyncToken& token)
{
    const uint64_t frameIdx = frame.FrameIndex();
    for (StagingSlot& staging : m_StagingSlots)
    {
        if (staging.InUse && !staging.TokenLatched && staging.SubmittedFramePtr == &frame &&
            staging.SubmittedFrameIndex == frameIdx)
        {
            staging.ReleaseToken = token;
            staging.TokenLatched = true;
            staging.SubmittedFramePtr = nullptr;
        }
    }
    for (RetiredBuffer& retired : m_RetiredBuffers)
    {
        if (!retired.TokenLatched && retired.SubmittedFramePtr == &frame && retired.SubmittedFrameIndex == frameIdx)
        {
            retired.ReleaseToken = token;
            retired.TokenLatched = true;
            retired.SubmittedFramePtr = nullptr;
        }
    }
}

void GITerrainBlasRings::OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame)
{
    for (StagingSlot& staging : m_StagingSlots)
    {
        if (staging.SubmittedFramePtr == &frame)
            staging.SubmittedFramePtr = nullptr;
    }
    for (RetiredBuffer& retired : m_RetiredBuffers)
    {
        if (retired.SubmittedFramePtr == &frame)
            retired.SubmittedFramePtr = nullptr;
    }
}

void GITerrainBlasRings::SetClaimed(bool claimed)
{
    if (m_Claimed == claimed)
        return;
    m_Claimed = claimed;
    if (!m_Claimed)
    {
        ReleaseCompletedStagingSlots();
        const bool anyInUse = HasAnyStagingSlotInUse();
        ReleaseGpuResources(/*immediate=*/!anyInUse);
    }
}

void GITerrainBlasRings::PublishTerrainSource(const TickDesc& desc, const void* publisherToken, bool isGameView)
{
    if (!desc.SampleHeight)
        return;
    if (publisherToken == nullptr)
    {
        assert(false && "PublishTerrainSource requires a non-null publisherToken");
        return;
    }
    if (m_HasPublishedSource)
    {
        const bool samePublisher = (m_PublishedOwner == publisherToken);
        if (!samePublisher)
        {
            if (m_PublishedIsGameView && !isGameView)
                return;
            if (m_PublishedIsGameView == isGameView && m_LastTickedOwner != nullptr &&
                m_PublishedOwner == m_LastTickedOwner)
            {
                return;
            }
        }
        else
        {
            m_PublishedSource = desc;
            m_PublishedSource.InvalidateAllTiles = false;
            m_PublishedSource.DirtyWorldRects = {};
            m_PublishedIsGameView = isGameView;
            if (desc.InvalidateAllTiles)
            {
                m_PublishedInvalidateAll = true;
                m_PublishedDirtyRects.clear();
            }
            else if (!m_PublishedInvalidateAll && !desc.DirtyWorldRects.empty())
            {
                m_PublishedDirtyRects.insert(m_PublishedDirtyRects.end(), desc.DirtyWorldRects.begin(),
                                             desc.DirtyWorldRects.end());
            }
            return;
        }
    }
    m_PublishedSource = desc;
    m_PublishedSource.InvalidateAllTiles = false;
    m_PublishedSource.DirtyWorldRects = {};
    m_PublishedOwner = publisherToken;
    m_PublishedIsGameView = isGameView;
    m_PublishedInvalidateAll = desc.InvalidateAllTiles;
    m_PublishedDirtyRects.clear();
    if (!m_PublishedInvalidateAll && !desc.DirtyWorldRects.empty())
        m_PublishedDirtyRects.assign(desc.DirtyWorldRects.begin(), desc.DirtyWorldRects.end());
    m_HasPublishedSource = true;
}

void GITerrainBlasRings::ClearPublishedTerrainSource(const void* publisherToken)
{
    if (publisherToken == nullptr)
    {
        assert(false && "ClearPublishedTerrainSource requires a non-null publisherToken");
        return;
    }
    if (m_PublishedOwner != publisherToken)
        return;
    m_HasPublishedSource = false;
    m_PublishedOwner = nullptr;
    m_PublishedIsGameView = false;
    m_PublishedInvalidateAll = false;
    m_PublishedDirtyRects.clear();
    m_PublishedSource = {};
}

void GITerrainBlasRings::InvalidateWorldRect(double minX, double minZ, double maxX, double maxZ)
{
    if (!std::isfinite(minX) || !std::isfinite(minZ) || !std::isfinite(maxX) || !std::isfinite(maxZ))
        return;
    if (maxX < minX)
        std::swap(minX, maxX);
    if (maxZ < minZ)
        std::swap(minZ, maxZ);

    for (auto& ring : m_Rings)
    {
        for (TileSlot& slot : ring)
        {
            if (!slot.Desired || slot.CellSizeMeters <= 0.0)
                continue;
            const double span = static_cast<double>(kTileCellsPerSide) * slot.CellSizeMeters;
            const double tileMinX = static_cast<double>(slot.TileX) * span;
            const double tileMinZ = static_cast<double>(slot.TileZ) * span;
            const bool overlaps = (tileMinX <= maxX) && ((tileMinX + span) >= minX) && (tileMinZ <= maxZ) &&
                                  ((tileMinZ + span) >= minZ);
            if (!overlaps)
                continue;
            slot.Unbuildable = false;
            if (slot.State == TileState::Ready || slot.State == TileState::BuildPending)
                slot.Dirty = true;
        }
    }
}

void GITerrainBlasRings::InvalidateAll()
{
    for (auto& ring : m_Rings)
    {
        for (TileSlot& slot : ring)
        {
            if (!slot.Desired)
                continue;
            slot.Unbuildable = false;
            if (slot.State == TileState::Ready || slot.State == TileState::BuildPending)
                slot.Dirty = true;
        }
    }
}

bool GITerrainBlasRings::TickPublished(Rendering::RenderGraph::RGFrame& frame)
{
    if (m_HasPublishedSource)
    {
        const TickDesc desc = m_PublishedSource;
        const void* const owner = m_PublishedOwner;
        const bool invalidateAll = m_PublishedInvalidateAll;
        m_HasPublishedSource = false;
        m_PublishedOwner = nullptr;
        m_PublishedIsGameView = false;
        m_PublishedInvalidateAll = false;
        m_PublishedSource = {};

        const bool ownerSwitched = (m_LastTickedOwner != nullptr && owner != m_LastTickedOwner);
        m_LastTickedOwner = owner;

        SetClaimed(true);
        if (ownerSwitched || invalidateAll)
        {
            InvalidateAll();
        }
        else
        {
            for (const GITerrainWorldRect& rect : m_PublishedDirtyRects)
                InvalidateWorldRect(rect.MinX, rect.MinZ, rect.MaxX, rect.MaxZ);
        }
        m_PublishedDirtyRects.clear();
        return Tick(frame, desc);
    }
    // No world published a terrain source this frame: advance the clock and reclaim completed staging
    // before unclaiming so finished prior-frame buffers free immediately rather than looking pre-execute.
    m_LastTickedOwner = nullptr;
    m_PublishedIsGameView = false;
    m_PublishedInvalidateAll = false;
    m_PublishedDirtyRects.clear();
    ++m_FrameClock;
    DrainRetiredBuffers();
    DrainPendingDestroyedBlas();
    ReleaseCompletedStagingSlots();
    if (m_Claimed)
        SetClaimed(false);
    m_TlasRows.clear();
    return false;
}

void GITerrainBlasRings::RecordDestroyedBlasBytes(uint64_t bytes)
{
    if (bytes == 0u)
        return;
    m_PendingDestroyedBlas.push_back(PendingDestroyedBlas{bytes, m_FrameClock});
    m_PendingDestroyedBlasBytes += bytes;
}

void GITerrainBlasRings::DrainPendingDestroyedBlas()
{
    if (m_PendingDestroyedBlas.empty())
        return;
    size_t writeIndex = 0u;
    for (size_t readIndex = 0u; readIndex < m_PendingDestroyedBlas.size(); ++readIndex)
    {
        const PendingDestroyedBlas& entry = m_PendingDestroyedBlas[readIndex];
        if ((m_FrameClock - entry.FrameStamp) > kBufferRetireMargin)
        {
            m_PendingDestroyedBlasBytes = (m_PendingDestroyedBlasBytes >= entry.Bytes)
                                              ? (m_PendingDestroyedBlasBytes - entry.Bytes)
                                              : 0u;
            continue;
        }
        m_PendingDestroyedBlas[writeIndex++] = entry;
    }
    m_PendingDestroyedBlas.resize(writeIndex);
}

void GITerrainBlasRings::ReleaseGpuResources(bool immediate)
{
    // Cancel any same-frame build pass before destroying its target BLAS handles.
    for (PassPayload& payload : m_PassPayloads)
    {
        if (payload.FrameStamp == m_FrameClock && !payload.Executed.load(std::memory_order_acquire))
            payload.Cancelled.store(true, std::memory_order_release);
    }

    Rendering::IAccelerationStructureBackend* backend = ResolveBackend();
    for (auto& ring : m_Rings)
    {
        for (TileSlot& slot : ring)
        {
            EvictSlot(backend, slot);
            slot.Desired = false;
            slot.PendingHoleEviction = false;
            slot.Dirty = false;
            slot.Unbuildable = false;
            slot.StitchEdgeMask = 0u;
        }
    }
    m_HasWindow = false;
    m_ActiveFootprint = {};
    m_LastTickedOwner = nullptr;
    m_LoggedBudgetStall = false;
    m_Ring0HoldBudgetStalled = false;
    m_HasLastAnchorSector = false;
    m_TlasRows.clear();
    m_TlasRowsDirty = true;

    const Rendering::RenderGraph::RGFrame* pendingFramePtr = nullptr;
    uint64_t pendingFrameIndex = 0u;
    bool hasPreExecutePending = false;
    Rendering::IDevice::GpuSyncToken fallbackToken{};
    if (!immediate)
    {
        for (const StagingSlot& staging : m_StagingSlots)
        {
            if (staging.InUse && staging.UsedFrame == m_FrameClock)
            {
                hasPreExecutePending = true;
                pendingFramePtr = staging.SubmittedFramePtr;
                pendingFrameIndex = staging.SubmittedFrameIndex;
                break;
            }
        }
        if (!hasPreExecutePending && m_Device)
            fallbackToken = m_Device->LastGraphicsSubmissionToken();
    }

    for (StagingSlot& staging : m_StagingSlots)
    {
        RetireStagingRing(staging.Ring, kTileVertexBufferBytes, staging, immediate, fallbackToken);
        RetireStagingRing(staging.IndexRing, kTileIndexBufferBytes, staging, immediate, fallbackToken);
        staging.DeviceAddress = 0u;
        staging.IndexAddress = 0u;
        staging.InUse = false;
        staging.UsedFrame = 0u;
        staging.SubmittedFramePtr = nullptr;
        staging.SubmittedFrameIndex = 0u;
        staging.ConfirmPayloadSlot = 0u;
        staging.ConfirmFrameStamp = 0u;
        staging.ReleaseToken = {};
        staging.TokenLatched = false;
    }
    m_StagingBufferBytes = 0u;

    if (m_SharedIndexRing.GetBuffer().IsValid())
    {
        if (immediate)
        {
            m_SharedIndexRing.Shutdown();
        }
        else
        {
            RetiredBuffer retired{};
            retired.Ring = std::move(m_SharedIndexRing);
            retired.Bytes = kTileIndexBufferBytes;
            retired.IsIndexBuffer = true;
            retired.FrameStamp = m_FrameClock;
            retired.SubmittedFramePtr = hasPreExecutePending ? pendingFramePtr : nullptr;
            retired.SubmittedFrameIndex = hasPreExecutePending ? pendingFrameIndex : 0u;
            retired.ReleaseToken = hasPreExecutePending ? Rendering::IDevice::GpuSyncToken{} : fallbackToken;
            retired.TokenLatched = !hasPreExecutePending;
            m_RetiredIndexBytes += retired.Bytes;
            m_RetiredBuffers.push_back(std::move(retired));
        }
        m_SharedIndexBufferAddress = 0u;
        m_SharedIndexBufferBytes = 0u;
    }
}

void GITerrainBlasRings::RetireStagingRing(Rendering::BufferRing& ring, uint64_t bytes, const StagingSlot& staging,
                                           bool immediate, const Rendering::IDevice::GpuSyncToken& fallbackToken)
{
    if (!ring.GetBuffer().IsValid())
        return;
    if (immediate)
    {
        ring.Shutdown();
        return;
    }
    // A build recorded this frame has not executed yet: the ring waits for that frame's submission.
    const bool preExecute = staging.InUse && staging.UsedFrame == m_FrameClock;
    RetiredBuffer retired{};
    retired.Ring = std::move(ring);
    retired.Bytes = bytes;
    // A staging index ring counts as staging bytes, not as the shared index buffer.
    retired.IsIndexBuffer = false;
    retired.FrameStamp = m_FrameClock;
    retired.SubmittedFramePtr = preExecute ? staging.SubmittedFramePtr : nullptr;
    retired.SubmittedFrameIndex = preExecute ? staging.SubmittedFrameIndex : 0u;
    retired.ReleaseToken = preExecute ? Rendering::IDevice::GpuSyncToken{}
                                      : (staging.TokenLatched ? staging.ReleaseToken : fallbackToken);
    retired.TokenLatched = !preExecute;
    m_RetiredStagingBytes += retired.Bytes;
    m_RetiredBuffers.push_back(std::move(retired));
}

bool GITerrainBlasRings::EnsureSharedBuffers()
{
    if (!m_Device)
        return false;

    if (!m_SharedIndexRing.GetBuffer().IsValid())
    {
        const auto indexUsage = static_cast<Rendering::BufferUsage>(
            static_cast<uint32_t>(Rendering::BufferUsage::Index |
                                  Rendering::BufferUsage::AccelerationStructureBuildInput |
                                  Rendering::BufferUsage::ShaderDeviceAddress));
        if (!m_SharedIndexRing.Initialize(m_Device, static_cast<size_t>(kTileIndexBufferBytes), indexUsage, 16u,
                                          "GI.TerrainBlas.SharedIB"))
        {
            Logger::Log::Warning("GITerrainBlasRings: failed to allocate shared 192 KiB index buffer");
            return false;
        }
        const uint64_t ibAddress = m_Device->GetBufferDeviceAddress(m_SharedIndexRing.GetBuffer());
        auto* indices = static_cast<uint16_t*>(m_SharedIndexRing.GetBasePtr());
        if (ibAddress == 0u || indices == nullptr)
        {
            m_SharedIndexRing.Shutdown();
            return false;
        }
        WriteTileCellIndices(indices, GITerrainTileCellRect{0u, 0u, kTileCellsPerSide, kTileCellsPerSide});
        m_Device->FlushMappedRange(m_SharedIndexRing.GetBuffer(), 0u, kTileIndexBufferBytes);
        m_SharedIndexBufferAddress = ibAddress;
        m_SharedIndexBufferBytes = kTileIndexBufferBytes;
    }

    const auto vertexUsage = static_cast<Rendering::BufferUsage>(
        static_cast<uint32_t>(Rendering::BufferUsage::Vertex |
                              Rendering::BufferUsage::AccelerationStructureBuildInput |
                              Rendering::BufferUsage::ShaderDeviceAddress));
    for (uint32_t i = 0u; i < kMaxStagingSlots; ++i)
    {
        StagingSlot& staging = m_StagingSlots[i];
        if (staging.Ring.GetBuffer().IsValid())
            continue;

        if (!staging.Ring.Initialize(m_Device, static_cast<size_t>(kTileVertexBufferBytes), vertexUsage, 16u,
                                     "GI.TerrainBlas.StagingVB"))
        {
            Logger::Log::Warning("GITerrainBlasRings: failed to allocate staging VB slot {}", i);
            return false;
        }
        const uint64_t address = m_Device->GetBufferDeviceAddress(staging.Ring.GetBuffer());
        if (address == 0u || staging.Ring.GetBasePtr() == nullptr)
        {
            staging.Ring.Shutdown();
            Logger::Log::Warning("GITerrainBlasRings: failed to map staging VB slot {}", i);
            return false;
        }
        staging.DeviceAddress = address;
        staging.InUse = false;
        staging.UsedFrame = 0u;
        staging.SubmittedFramePtr = nullptr;
        staging.SubmittedFrameIndex = 0u;
        staging.ConfirmPayloadSlot = 0u;
        staging.ConfirmFrameStamp = 0u;
        staging.TokenLatched = false;
        staging.ReleaseToken = {};
        m_StagingBufferBytes += kTileVertexBufferBytes;
    }

    return true;
}

GITerrainTileCellRect GITerrainBlasRings::ComputeTileCellRect(double tileMinX, double tileMinZ, double cellSize,
                                                              const GITerrainFootprintBounds& footprint) noexcept
{
    GITerrainTileCellRect cells{};
    AxisCellsWithArea(tileMinX, cellSize, footprint.MinX, footprint.MaxX, footprint.Valid, cells.MinX, cells.MaxX);
    AxisCellsWithArea(tileMinZ, cellSize, footprint.MinZ, footprint.MaxZ, footprint.Valid, cells.MinZ, cells.MaxZ);
    return cells;
}

bool GITerrainBlasRings::EnsureStagingIndexRing(StagingSlot& staging)
{
    if (staging.IndexRing.GetBuffer().IsValid())
        return true;
    const auto indexUsage = static_cast<Rendering::BufferUsage>(
        static_cast<uint32_t>(Rendering::BufferUsage::Index | Rendering::BufferUsage::AccelerationStructureBuildInput |
                              Rendering::BufferUsage::ShaderDeviceAddress));
    if (!staging.IndexRing.Initialize(m_Device, static_cast<size_t>(kTileIndexBufferBytes), indexUsage, 16u,
                                      "GI.TerrainBlas.StagingIB"))
    {
        Logger::Log::Warning("GITerrainBlasRings: failed to allocate a staging index buffer for an edge tile");
        return false;
    }
    const uint64_t address = m_Device->GetBufferDeviceAddress(staging.IndexRing.GetBuffer());
    if (address == 0u || staging.IndexRing.GetBasePtr() == nullptr)
    {
        staging.IndexRing.Shutdown();
        Logger::Log::Warning("GITerrainBlasRings: failed to map a staging index buffer for an edge tile");
        return false;
    }
    staging.IndexAddress = address;
    m_StagingBufferBytes += kTileIndexBufferBytes;
    return true;
}

void GITerrainBlasRings::DrainRetiredBuffers()
{
    if (m_RetiredBuffers.empty() || !m_Device)
        return;

    size_t writeIndex = 0u;
    for (size_t readIndex = 0u; readIndex < m_RetiredBuffers.size(); ++readIndex)
    {
        RetiredBuffer& retired = m_RetiredBuffers[readIndex];
        // Never destroy a buffer on the same frame clock it was retired (Execute may still run).
        if (retired.FrameStamp == m_FrameClock)
        {
            if (writeIndex != readIndex)
                m_RetiredBuffers[writeIndex] = std::move(retired);
            ++writeIndex;
            continue;
        }

        if (!retired.TokenLatched && retired.SubmittedFramePtr == nullptr)
        {
            retired.ReleaseToken = m_Device->LastGraphicsSubmissionToken();
            retired.TokenLatched = true;
        }

        bool canDestroy = false;
        if (retired.TokenLatched)
        {
            const auto status = retired.ReleaseToken.IsValid() ? m_Device->QueryGpuSyncToken(retired.ReleaseToken)
                                                               : Rendering::IDevice::GpuSyncStatus::Unknown;
            if (status == Rendering::IDevice::GpuSyncStatus::Complete)
                canDestroy = true;
            else if (status == Rendering::IDevice::GpuSyncStatus::Unknown &&
                     (m_FrameClock - retired.FrameStamp) > kBufferRetireMargin)
                canDestroy = true;
        }
        else if ((m_FrameClock - retired.FrameStamp) > kBufferRetireMargin)
        {
            canDestroy = true;
        }

        if (canDestroy)
        {
            if (retired.IsIndexBuffer)
                m_RetiredIndexBytes = (m_RetiredIndexBytes >= retired.Bytes) ? (m_RetiredIndexBytes - retired.Bytes) : 0u;
            else
                m_RetiredStagingBytes =
                    (m_RetiredStagingBytes >= retired.Bytes) ? (m_RetiredStagingBytes - retired.Bytes) : 0u;
            retired.Ring.Shutdown();
            continue;
        }
        if (writeIndex != readIndex)
            m_RetiredBuffers[writeIndex] = std::move(retired);
        ++writeIndex;
    }
    m_RetiredBuffers.resize(writeIndex);
}

bool GITerrainBlasRings::WasPayloadExecuted(uint32_t payloadSlot, uint64_t frameStamp) const
{
    if (payloadSlot >= kPassPayloadRingSlots)
        return false;
    const PassPayload& payload = m_PassPayloads[payloadSlot];
    return payload.FrameStamp == frameStamp && payload.Executed.load(std::memory_order_acquire);
}

void GITerrainBlasRings::ReleaseCompletedStagingSlots()
{
    if (!m_Device)
        return;

    for (StagingSlot& staging : m_StagingSlots)
    {
        if (!staging.InUse)
            continue;

        // Current frame's build may not have executed yet; never treat same-frame slots as culled.
        if (staging.UsedFrame == m_FrameClock)
            continue;

        if (!staging.TokenLatched)
        {
            if (!WasPayloadExecuted(staging.ConfirmPayloadSlot, staging.ConfirmFrameStamp))
            {
                staging.InUse = false;
                staging.SubmittedFramePtr = nullptr;
                continue;
            }
            staging.ReleaseToken = m_Device->LastGraphicsSubmissionToken();
            staging.TokenLatched = true;
            staging.SubmittedFramePtr = nullptr;
        }

        const auto status = staging.ReleaseToken.IsValid() ? m_Device->QueryGpuSyncToken(staging.ReleaseToken)
                                                           : Rendering::IDevice::GpuSyncStatus::Unknown;
        const bool tokenComplete = (status == Rendering::IDevice::GpuSyncStatus::Complete);
        const bool unknownFallback = (status == Rendering::IDevice::GpuSyncStatus::Unknown) &&
                                     ((m_FrameClock - staging.UsedFrame) > kBufferRetireMargin);
        if (tokenComplete || unknownFallback)
        {
            staging.InUse = false;
            staging.TokenLatched = false;
            staging.ReleaseToken = {};
            staging.SubmittedFramePtr = nullptr;
        }
    }
}

bool GITerrainBlasRings::HasAnyStagingSlotInUse() const
{
    for (const StagingSlot& staging : m_StagingSlots)
    {
        if (staging.InUse)
            return true;
    }
    return false;
}

void GITerrainBlasRings::ConfirmExecutedBuilds(Rendering::IAccelerationStructureBackend* backend)
{
    for (auto& ring : m_Rings)
    {
        for (TileSlot& slot : ring)
        {
            if (slot.PendingReplacementBlas.IsValid())
            {
                if (WasPayloadExecuted(slot.ConfirmPayloadSlot, slot.ConfirmFrameStamp))
                {
                    // Swap replacement BLAS in and defer-destroy the superseded BLAS without any gap frame.
                    const Rendering::AccelerationStructureHandle oldHandle = slot.Blas;
                    const uint64_t oldBytes = slot.BlasBytes;
                    const bool oldCompacted = slot.IsCompacted;

                    slot.Blas = slot.PendingReplacementBlas;
                    slot.BlasAddress = slot.PendingReplacementBlasAddress;
                    slot.BlasBytes = slot.PendingReplacementBlasBytes;
                    slot.SectorLocalMatrix = slot.PendingSectorLocalMatrix;
                    slot.SectorPacked[0] = slot.PendingSectorPacked[0];
                    slot.SectorPacked[1] = slot.PendingSectorPacked[1];
                    slot.IsCompacted = false;
                    slot.Compaction = CompactionState::NotStarted;
                    slot.PendingReplacementBlas = {};
                    slot.PendingReplacementBlasAddress = 0u;
                    slot.PendingReplacementBlasBytes = 0u;

                    if (oldHandle.IsValid())
                    {
                        if (backend)
                            backend->DestroyBlas(oldHandle);
                        RecordDestroyedBlasBytes(oldBytes);
                        if (m_LiveBlasCount > 0u)
                            --m_LiveBlasCount;
                        m_TotalTerrainBlasBytes = (m_TotalTerrainBlasBytes >= oldBytes)
                                                      ? (m_TotalTerrainBlasBytes - oldBytes)
                                                      : 0u;
                        if (oldCompacted)
                        {
                            if (m_CompactedTileCount > 0u)
                                --m_CompactedTileCount;
                            m_CompactedTerrainBlasBytes = (m_CompactedTerrainBlasBytes >= oldBytes)
                                                              ? (m_CompactedTerrainBlasBytes - oldBytes)
                                                              : 0u;
                        }
                        else
                        {
                            m_UncompactedTerrainBlasBytes = (m_UncompactedTerrainBlasBytes >= oldBytes)
                                                                ? (m_UncompactedTerrainBlasBytes - oldBytes)
                                                                : 0u;
                        }
                        ++m_TotalBlasDestroys;
                    }
                    m_TlasRowsDirty = true;
                }
                else
                {
                    // Replacement pass did not execute; discard unbuilt replacement and retry while keeping old Ready.
                    if (backend)
                        backend->DestroyBlas(slot.PendingReplacementBlas);
                    RecordDestroyedBlasBytes(slot.PendingReplacementBlasBytes);
                    if (m_LiveBlasCount > 0u)
                        --m_LiveBlasCount;
                    m_TotalTerrainBlasBytes = (m_TotalTerrainBlasBytes >= slot.PendingReplacementBlasBytes)
                                                  ? (m_TotalTerrainBlasBytes - slot.PendingReplacementBlasBytes)
                                                  : 0u;
                    m_UncompactedTerrainBlasBytes =
                        (m_UncompactedTerrainBlasBytes >= slot.PendingReplacementBlasBytes)
                            ? (m_UncompactedTerrainBlasBytes - slot.PendingReplacementBlasBytes)
                            : 0u;
                    ++m_TotalBlasDestroys;
                    slot.PendingReplacementBlas = {};
                    slot.PendingReplacementBlasAddress = 0u;
                    slot.PendingReplacementBlasBytes = 0u;
                    slot.Dirty = true;
                }
                continue;
            }

            if (slot.State != TileState::BuildPending)
                continue;
            if (WasPayloadExecuted(slot.ConfirmPayloadSlot, slot.ConfirmFrameStamp))
            {
                slot.State = TileState::Ready;
                ++m_ReadyTileCount;
                m_TlasRowsDirty = true;
            }
            else
            {
                // Unexecuted or culled build pass: drop unbuilt BLAS and re-queue cleanly.
                EvictSlot(backend, slot);
                if (slot.Desired)
                    slot.State = TileState::NeedsBuild;
            }
        }
    }
}

void GITerrainBlasRings::EvictSlot(Rendering::IAccelerationStructureBackend* backend, TileSlot& slot)
{
    if (slot.State == TileState::Ready)
    {
        if (m_ReadyTileCount > 0u)
            --m_ReadyTileCount;
        m_TlasRowsDirty = true;
    }
    if (slot.PendingReplacementBlas.IsValid())
    {
        if (backend)
            backend->DestroyBlas(slot.PendingReplacementBlas);
        RecordDestroyedBlasBytes(slot.PendingReplacementBlasBytes);
        if (m_LiveBlasCount > 0u)
            --m_LiveBlasCount;
        m_TotalTerrainBlasBytes = (m_TotalTerrainBlasBytes >= slot.PendingReplacementBlasBytes)
                                      ? (m_TotalTerrainBlasBytes - slot.PendingReplacementBlasBytes)
                                      : 0u;
        m_UncompactedTerrainBlasBytes = (m_UncompactedTerrainBlasBytes >= slot.PendingReplacementBlasBytes)
                                            ? (m_UncompactedTerrainBlasBytes - slot.PendingReplacementBlasBytes)
                                            : 0u;
        ++m_TotalBlasDestroys;
        slot.PendingReplacementBlas = {};
        slot.PendingReplacementBlasAddress = 0u;
        slot.PendingReplacementBlasBytes = 0u;
    }
    if (slot.Blas.IsValid())
    {
        if (backend)
            backend->DestroyBlas(slot.Blas);
        RecordDestroyedBlasBytes(slot.BlasBytes);
        if (m_LiveBlasCount > 0u)
            --m_LiveBlasCount;
        m_TotalTerrainBlasBytes =
            (m_TotalTerrainBlasBytes >= slot.BlasBytes) ? (m_TotalTerrainBlasBytes - slot.BlasBytes) : 0u;
        if (slot.IsCompacted)
        {
            if (m_CompactedTileCount > 0u)
                --m_CompactedTileCount;
            m_CompactedTerrainBlasBytes =
                (m_CompactedTerrainBlasBytes >= slot.BlasBytes) ? (m_CompactedTerrainBlasBytes - slot.BlasBytes) : 0u;
        }
        else
        {
            m_UncompactedTerrainBlasBytes = (m_UncompactedTerrainBlasBytes >= slot.BlasBytes)
                                                ? (m_UncompactedTerrainBlasBytes - slot.BlasBytes)
                                                : 0u;
        }
        ++m_TotalBlasDestroys;
    }
    slot.Blas = {};
    slot.BlasAddress = 0u;
    slot.BlasBytes = 0u;
    slot.IsCompacted = false;
    slot.Compaction = CompactionState::NotStarted;
    slot.PendingHoleEviction = false;
    slot.Dirty = false;
    slot.Unbuildable = false;
    slot.ConfirmPayloadSlot = 0u;
    slot.ConfirmFrameStamp = 0u;
    slot.State = TileState::Empty;
}

void GITerrainBlasRings::RetireCoveredRing1HoleTiles(Rendering::IAccelerationStructureBackend* backend)
{
    const double tileSpan0 = static_cast<double>(kTileCellsPerSide) * m_ActiveBaseCellSize;
    const int64_t targetRing0BaseX = 2 * (m_Ring1BaseX + 1);
    const int64_t targetRing0BaseZ = 2 * (m_Ring1BaseZ + 1);
    for (TileSlot& slot : m_Rings[1])
    {
        if (!slot.PendingHoleEviction)
            continue;
        bool allIntersectingCovered = true;
        for (int64_t dz = 0; dz < 2 && allIntersectingCovered; ++dz)
        {
            for (int64_t dx = 0; dx < 2 && allIntersectingCovered; ++dx)
            {
                const int64_t tx0 = slot.TileX * 2 + dx;
                const int64_t tz0 = slot.TileZ * 2 + dz;
                if (tileSpan0 > 0.0 &&
                    ComputeTileCellRect(static_cast<double>(tx0) * tileSpan0, static_cast<double>(tz0) * tileSpan0,
                                        m_ActiveBaseCellSize, m_ActiveFootprint)
                        .IsEmpty())
                {
                    continue;
                }
                const uint32_t slot0Idx = ToroidalMod4(tz0) * kRingGridSide + ToroidalMod4(tx0);
                const TileSlot& cover = m_Rings[0][slot0Idx];
                if (!cover.Desired || cover.TileX != tx0 || cover.TileZ != tz0 || cover.State != TileState::Ready)
                    allIntersectingCovered = false;
            }
        }
        // Evict once all intersecting Ring 0 children are ready, or if the tile lies outside Ring 1's target hole.
        const bool insideTargetRing0Window =
            m_HasWindow && (slot.TileX * 2 >= targetRing0BaseX) && (slot.TileX * 2 + 1 < targetRing0BaseX + 4) &&
            (slot.TileZ * 2 >= targetRing0BaseZ) && (slot.TileZ * 2 + 1 < targetRing0BaseZ + 4);
        if (allIntersectingCovered || !insideTargetRing0Window)
        {
            EvictSlot(backend, slot);
            slot.Desired = false;
        }
    }
}

bool GITerrainBlasRings::IsRing0ShiftPending() const noexcept
{
    return m_HasWindow && (m_Ring0BaseX != 2 * (m_Ring1BaseX + 1) || m_Ring0BaseZ != 2 * (m_Ring1BaseZ + 1));
}

bool GITerrainBlasRings::IsBlockingTrailingRing1Tile(const TileSlot& ring1Slot, int64_t targetBase0X,
                                                     int64_t targetBase0Z) const noexcept
{
    if (!m_HasWindow || !ring1Slot.Desired || ring1Slot.State == TileState::Ready || ring1Slot.Unbuildable)
        return false;
    for (int64_t oz = 0; oz < 2; ++oz)
    {
        for (int64_t ox = 0; ox < 2; ++ox)
        {
            const int64_t tx0 = ring1Slot.TileX * 2 + ox;
            const int64_t tz0 = ring1Slot.TileZ * 2 + oz;
            const bool inOldRing0 =
                (tx0 >= m_Ring0BaseX && tx0 < m_Ring0BaseX + static_cast<int64_t>(kRingGridSide) &&
                 tz0 >= m_Ring0BaseZ && tz0 < m_Ring0BaseZ + static_cast<int64_t>(kRingGridSide));
            if (!inOldRing0)
                continue;
            const bool inTargetRing0 =
                (tx0 >= targetBase0X && tx0 < targetBase0X + static_cast<int64_t>(kRingGridSide) &&
                 tz0 >= targetBase0Z && tz0 < targetBase0Z + static_cast<int64_t>(kRingGridSide));
            if (inTargetRing0)
                continue;
            const uint32_t slot0Idx = ToroidalMod4(tz0) * kRingGridSide + ToroidalMod4(tx0);
            const TileSlot& child = m_Rings[0][slot0Idx];
            if (child.State == TileState::Ready && child.TileX == tx0 && child.TileZ == tz0)
                return true;
        }
    }
    return false;
}

bool GITerrainBlasRings::HasBlockingTrailingRing1Tile(int64_t targetBase0X, int64_t targetBase0Z) const noexcept
{
    for (const TileSlot& slot : m_Rings[1])
    {
        if (IsBlockingTrailingRing1Tile(slot, targetBase0X, targetBase0Z))
            return true;
    }
    return false;
}

void GITerrainBlasRings::UpdateRingWindows(Rendering::IAccelerationStructureBackend* backend,
                                           const Mathematics::WorldPosition& anchorPosWS, double baseCellSize,
                                           const GITerrainFootprintBounds& footprint)
{
    const double tileSpan0 = static_cast<double>(kTileCellsPerSide) * baseCellSize;
    const double tileSpan1 = tileSpan0 * 2.0;

    const bool keepHysteresis = m_HasWindow && baseCellSize == m_ActiveBaseCellSize;

    // Lock Ring 0 inside Ring 1's central 2x2 hole with deadband hysteresis per axis.
    const double centerX = (static_cast<double>(m_Ring1BaseX) + 2.0) * tileSpan1;
    const double centerZ = (static_cast<double>(m_Ring1BaseZ) + 2.0) * tileSpan1;
    const double deadband = kScrollHysteresisRatio * tileSpan1;
    const int64_t desiredBase1X = (keepHysteresis && std::fabs(anchorPosWS.X - centerX) <= deadband)
                                      ? m_Ring1BaseX
                                      : (static_cast<int64_t>(std::floor(anchorPosWS.X / tileSpan1 + 0.5)) - 2);
    const int64_t desiredBase1Z = (keepHysteresis && std::fabs(anchorPosWS.Z - centerZ) <= deadband)
                                      ? m_Ring1BaseZ
                                      : (static_cast<int64_t>(std::floor(anchorPosWS.Z / tileSpan1 + 0.5)) - 2);
    const int64_t desiredBase0X = 2 * (desiredBase1X + 1);
    const int64_t desiredBase0Z = 2 * (desiredBase1Z + 1);

    const bool footprintChanged = !(footprint == m_ActiveFootprint);
    if (m_HasWindow && baseCellSize == m_ActiveBaseCellSize && !footprintChanged &&
        desiredBase0X == m_Ring0BaseX && desiredBase0Z == m_Ring0BaseZ &&
        desiredBase1X == m_Ring1BaseX && desiredBase1Z == m_Ring1BaseZ)
    {
        m_Ring0HoldBudgetStalled = false;
        return;
    }

    // Phase 1: Reconcile Ring 1 first (outer 12 slots; hole tiles retained until covered by Ready Ring 0).
    const double ring1CellSize = baseCellSize * 2.0;
    for (uint32_t dz = 0u; dz < kRingGridSide; ++dz)
    {
        for (uint32_t dx = 0u; dx < kRingGridSide; ++dx)
        {
            const int64_t tx = desiredBase1X + static_cast<int64_t>(dx);
            const int64_t tz = desiredBase1Z + static_cast<int64_t>(dz);
            const uint32_t slotIdx = ToroidalMod4(tz) * kRingGridSide + ToroidalMod4(tx);
            TileSlot& slot = m_Rings[1][slotIdx];
            const bool isInnerHole = (dx >= 1u && dx <= 2u && dz >= 1u && dz <= 2u);
            if (isInnerHole)
            {
                if (slot.State == TileState::Ready && slot.TileX == tx && slot.TileZ == tz &&
                    slot.CellSizeMeters == ring1CellSize)
                {
                    // Retain as zero-hole stand-in until all covering Ring 0 tiles confirm Ready.
                    slot.Desired = false;
                    slot.PendingHoleEviction = true;
                }
                else
                {
                    EvictSlot(backend, slot);
                    slot.Desired = false;
                }
                continue;
            }

            const double tileMinX = static_cast<double>(tx) * tileSpan1;
            const double tileMinZ = static_cast<double>(tz) * tileSpan1;
            if (ComputeTileCellRect(tileMinX, tileMinZ, ring1CellSize, footprint).IsEmpty())
            {
                EvictSlot(backend, slot);
                slot.Desired = false;
                continue;
            }
            if ((slot.Desired || slot.PendingHoleEviction) && slot.TileX == tx && slot.TileZ == tz &&
                slot.CellSizeMeters == ring1CellSize)
            {
                slot.Desired = true;
                slot.PendingHoleEviction = false;
                const bool clampChanged =
                    footprintChanged &&
                    (!TileContainedInFootprint(tileMinX, tileMinZ, tileSpan1, m_ActiveFootprint) ||
                     !TileContainedInFootprint(tileMinX, tileMinZ, tileSpan1, footprint));
                if (clampChanged && (slot.State == TileState::Ready || slot.State == TileState::BuildPending))
                {
                    slot.Dirty = true;
                    slot.Unbuildable = false;
                }
                continue;
            }
            EvictSlot(backend, slot);
            slot.Desired = true;
            slot.TileX = tx;
            slot.TileZ = tz;
            slot.CellSizeMeters = ring1CellSize;
            slot.Unbuildable = false;
            slot.State = TileState::NeedsBuild;
        }
    }

    // Phase 2: Hold Ring 0 across a single-step scroll until the newly exposed trailing Ring 1 tiles
    // covering departing Ready Ring 0 tiles confirm Ready so the trailing strip never opens a sky hole.
    const bool localRing0Scroll =
        m_HasWindow && baseCellSize == m_ActiveBaseCellSize &&
        (desiredBase0X != m_Ring0BaseX || desiredBase0Z != m_Ring0BaseZ) &&
        std::llabs(desiredBase0X - m_Ring0BaseX) <= 2 && std::llabs(desiredBase0Z - m_Ring0BaseZ) <= 2;
    if (localRing0Scroll && !m_Ring0HoldBudgetStalled && HasBlockingTrailingRing1Tile(desiredBase0X, desiredBase0Z))
    {
        if (footprintChanged)
        {
            for (uint32_t dz = 0u; dz < kRingGridSide; ++dz)
            {
                for (uint32_t dx = 0u; dx < kRingGridSide; ++dx)
                {
                    const int64_t tx = m_Ring0BaseX + static_cast<int64_t>(dx);
                    const int64_t tz = m_Ring0BaseZ + static_cast<int64_t>(dz);
                    const uint32_t slotIdx = ToroidalMod4(tz) * kRingGridSide + ToroidalMod4(tx);
                    TileSlot& slot = m_Rings[0][slotIdx];
                    const double tileMinX = static_cast<double>(tx) * tileSpan0;
                    const double tileMinZ = static_cast<double>(tz) * tileSpan0;
                    if (ComputeTileCellRect(tileMinX, tileMinZ, baseCellSize, footprint).IsEmpty())
                    {
                        EvictSlot(backend, slot);
                        slot.Desired = false;
                        slot.StitchEdgeMask = 0u;
                        continue;
                    }
                    if (slot.Desired && slot.TileX == tx && slot.TileZ == tz && slot.CellSizeMeters == baseCellSize)
                    {
                        const bool clampChanged =
                            !TileContainedInFootprint(tileMinX, tileMinZ, tileSpan0, m_ActiveFootprint) ||
                            !TileContainedInFootprint(tileMinX, tileMinZ, tileSpan0, footprint);
                        if (clampChanged)
                        {
                            if (slot.State == TileState::Ready || slot.State == TileState::BuildPending)
                                slot.Dirty = true;
                            slot.Unbuildable = false;
                        }
                    }
                }
            }
        }
        m_HasWindow = true;
        m_ActiveBaseCellSize = baseCellSize;
        m_ActiveFootprint = footprint;
        m_Ring1BaseX = desiredBase1X;
        m_Ring1BaseZ = desiredBase1Z;
        m_TlasRowsDirty = true;
        return;
    }

    // Reconcile Ring 0 (all 4x4 = 16 slots active inside footprint bounds).
    for (uint32_t dz = 0u; dz < kRingGridSide; ++dz)
    {
        for (uint32_t dx = 0u; dx < kRingGridSide; ++dx)
        {
            const int64_t tx = desiredBase0X + static_cast<int64_t>(dx);
            const int64_t tz = desiredBase0Z + static_cast<int64_t>(dz);
            const uint32_t slotIdx = ToroidalMod4(tz) * kRingGridSide + ToroidalMod4(tx);
            TileSlot& slot = m_Rings[0][slotIdx];
            const double tileMinX = static_cast<double>(tx) * tileSpan0;
            const double tileMinZ = static_cast<double>(tz) * tileSpan0;
            if (ComputeTileCellRect(tileMinX, tileMinZ, baseCellSize, footprint).IsEmpty())
            {
                EvictSlot(backend, slot);
                slot.Desired = false;
                slot.StitchEdgeMask = 0u;
                continue;
            }
            const uint8_t desiredStitch = ComputeRing0StitchMask(dx, dz);
            if (slot.Desired && slot.TileX == tx && slot.TileZ == tz && slot.CellSizeMeters == baseCellSize)
            {
                const bool clampChanged =
                    footprintChanged &&
                    (!TileContainedInFootprint(tileMinX, tileMinZ, tileSpan0, m_ActiveFootprint) ||
                     !TileContainedInFootprint(tileMinX, tileMinZ, tileSpan0, footprint));
                if (slot.StitchEdgeMask != desiredStitch || clampChanged)
                {
                    slot.StitchEdgeMask = desiredStitch;
                    if (slot.State == TileState::Ready || slot.State == TileState::BuildPending)
                        slot.Dirty = true;
                    slot.Unbuildable = false;
                }
                continue;
            }
            EvictSlot(backend, slot);
            slot.Desired = true;
            slot.TileX = tx;
            slot.TileZ = tz;
            slot.CellSizeMeters = baseCellSize;
            slot.StitchEdgeMask = desiredStitch;
            slot.Unbuildable = false;
            slot.State = TileState::NeedsBuild;
        }
    }

    if (m_Ring0BaseX != desiredBase0X || m_Ring0BaseZ != desiredBase0Z)
        m_TlasRowsDirty = true;
    m_Ring0HoldBudgetStalled = false;
    m_HasWindow = true;
    m_ActiveBaseCellSize = baseCellSize;
    m_ActiveFootprint = footprint;
    m_Ring0BaseX = desiredBase0X;
    m_Ring0BaseZ = desiredBase0Z;
    m_Ring1BaseX = desiredBase1X;
    m_Ring1BaseZ = desiredBase1Z;
}

uint32_t GITerrainBlasRings::CountInFlightCompactions() const
{
    uint32_t inFlight = 0u;
    for (const auto& ring : m_Rings)
    {
        for (const TileSlot& slot : ring)
        {
            if (slot.State == TileState::Ready && slot.Compaction == CompactionState::InFlight)
                ++inFlight;
        }
    }
    return inFlight;
}

uint32_t GITerrainBlasRings::CountPendingHoleTiles() const
{
    uint32_t count = 0u;
    for (const TileSlot& slot : m_Rings[1])
    {
        if (slot.PendingHoleEviction)
            ++count;
    }
    return count;
}

uint64_t GITerrainBlasRings::ComputeEffectiveTerrainBlasBytes() const
{
    const uint64_t estCompacted =
        (m_LastCompactedTileBytes > 0u) ? m_LastCompactedTileBytes : m_LastUncompactedTileBytes;
    const uint64_t inFlightDestBytes = static_cast<uint64_t>(CountInFlightCompactions()) * estCompacted;
    return m_TotalTerrainBlasBytes + inFlightDestBytes + m_PendingDestroyedBlasBytes;
}

bool GITerrainBlasRings::HasAnyBuildInFlight() const noexcept
{
    for (const auto& ring : m_Rings)
    {
        for (const TileSlot& slot : ring)
        {
            if (slot.State == TileState::BuildPending || slot.PendingReplacementBlas.IsValid())
                return true;
        }
    }
    return false;
}

bool GITerrainBlasRings::HasQueuedTileBuilds() const
{
    for (const auto& ring : m_Rings)
    {
        for (const TileSlot& slot : ring)
        {
            if (!slot.Desired || slot.Unbuildable)
                continue;
            if (slot.State == TileState::NeedsBuild ||
                (slot.State == TileState::Ready && slot.Dirty && !slot.PendingReplacementBlas.IsValid()))
            {
                return true;
            }
        }
    }
    return false;
}

void GITerrainBlasRings::ApplyCompactedBlas(Rendering::IAccelerationStructureBackend* backend, TileSlot& slot,
                                            Rendering::AccelerationStructureHandle compactedHandle,
                                            uint64_t compactedBytes)
{
    const Rendering::AccelerationStructureHandle oldHandle = slot.Blas;
    const uint64_t oldBytes = slot.BlasBytes;

    slot.Blas = compactedHandle;
    slot.BlasAddress = backend->GetBlasDeviceAddress(compactedHandle);
    slot.BlasBytes = compactedBytes;
    slot.IsCompacted = true;
    slot.Compaction = CompactionState::Done;

    m_TotalTerrainBlasBytes =
        (m_TotalTerrainBlasBytes >= oldBytes) ? (m_TotalTerrainBlasBytes - oldBytes + compactedBytes) : compactedBytes;
    m_UncompactedTerrainBlasBytes =
        (m_UncompactedTerrainBlasBytes >= oldBytes) ? (m_UncompactedTerrainBlasBytes - oldBytes) : 0u;
    m_CompactedTerrainBlasBytes += compactedBytes;
    ++m_CompactedTileCount;
    m_LastCompactedTileBytes = std::max(m_LastCompactedTileBytes, compactedBytes);
    ++m_TotalBlasCreates;

    backend->DestroyBlas(oldHandle);
    RecordDestroyedBlasBytes(oldBytes);
    ++m_TotalBlasDestroys;
    m_TlasRowsDirty = true;
}

void GITerrainBlasRings::AdvanceCompactions(Rendering::IAccelerationStructureBackend* backend, uint64_t capBytes)
{
    if (!backend)
        return;

    uint32_t inFlightCount = 0u;

    // Poll active in-flight compactions first so completed copies immediately swap and free VRAM.
    for (auto& ring : m_Rings)
    {
        for (TileSlot& slot : ring)
        {
            if (slot.State != TileState::Ready || slot.Compaction != CompactionState::InFlight || !slot.Blas.IsValid())
                continue;
            const uint64_t bytesBefore = backend->GetTotalBlasMemoryBytes();
            const Rendering::BlasCompactionResult result = backend->TryCompactBlas(slot.Blas);
            if (result.Status == Rendering::BlasCompactionStatus::Pending)
            {
                ++inFlightCount;
                continue;
            }
            if (result.Status == Rendering::BlasCompactionStatus::Ready && result.Handle.IsValid())
            {
                const uint64_t bytesAfter = backend->GetTotalBlasMemoryBytes();
                const uint64_t compactedBytes = (bytesAfter >= bytesBefore) ? (bytesAfter - bytesBefore) : 0u;
                ApplyCompactedBlas(backend, slot, result.Handle, compactedBytes);
            }
            else
            {
                slot.Compaction = CompactionState::Done;
            }
        }
    }

    // Start new compactions on ready uncompacted desired tiles within the bounded in-flight and VRAM caps.
    const uint64_t estCompacted =
        (m_LastCompactedTileBytes > 0u) ? m_LastCompactedTileBytes : m_LastUncompactedTileBytes;
    for (auto& ring : m_Rings)
    {
        for (TileSlot& slot : ring)
        {
            if (inFlightCount >= kMaxCompactionsInFlight)
                return;
            if (!slot.Desired || slot.State != TileState::Ready || slot.Compaction != CompactionState::NotStarted ||
                !slot.Blas.IsValid())
            {
                continue;
            }
            if (estCompacted > 0u && (inFlightCount > 0u || m_PendingDestroyedBlasBytes > 0u) &&
                (ComputeEffectiveTerrainBlasBytes() + estCompacted) > capBytes)
            {
                return;
            }
            const uint64_t bytesBefore = backend->GetTotalBlasMemoryBytes();
            const Rendering::BlasCompactionResult result = backend->TryCompactBlas(slot.Blas);
            if (result.Status == Rendering::BlasCompactionStatus::Pending)
            {
                slot.Compaction = CompactionState::InFlight;
                ++inFlightCount;
            }
            else if (result.Status == Rendering::BlasCompactionStatus::Ready && result.Handle.IsValid())
            {
                const uint64_t bytesAfter = backend->GetTotalBlasMemoryBytes();
                const uint64_t compactedBytes = (bytesAfter >= bytesBefore) ? (bytesAfter - bytesBefore) : 0u;
                ApplyCompactedBlas(backend, slot, result.Handle, compactedBytes);
            }
            else
            {
                slot.Compaction = CompactionState::Done;
            }
        }
    }
}

void GITerrainBlasRings::BuildQueuedTiles(Rendering::IAccelerationStructureBackend* backend,
                                          const Rendering::RenderGraph::RGFrame& frame, const TickDesc& desc,
                                          double baseCellSize, PassPayload& payload, uint32_t payloadSlot)
{
    const uint32_t maxBuilds = std::min(desc.MaxBuildsPerFrame, kMaxStagingSlots);
    if (maxBuilds == 0u || !backend || !desc.SampleHeight)
        return;

    m_QueuedScratch.clear();
    const bool ring0ShiftPending = IsRing0ShiftPending();
    const int64_t targetBase0X = 2 * (m_Ring1BaseX + 1);
    const int64_t targetBase0Z = 2 * (m_Ring1BaseZ + 1);
    for (uint32_t r = 0u; r < kRingCount; ++r)
    {
        const double ringCellSize = (r == 0u) ? baseCellSize : (baseCellSize * 2.0);
        const double tileSpan = static_cast<double>(kTileCellsPerSide) * ringCellSize;
        for (uint32_t s = 0u; s < kRingSlotsPerRing; ++s)
        {
            const TileSlot& slot = m_Rings[r][s];
            if (!slot.Desired || slot.Unbuildable)
                continue;
            const bool needsInitial = (slot.State == TileState::NeedsBuild);
            const bool needsReplacement =
                (slot.State == TileState::Ready && slot.Dirty && !slot.PendingReplacementBlas.IsValid());
            if (!needsInitial && !needsReplacement)
                continue;
            uint8_t priority = (r == 0u) ? 1u : 2u;
            if (r == 1u && ring0ShiftPending)
            {
                if (IsBlockingTrailingRing1Tile(slot, targetBase0X, targetBase0Z))
                    priority = 0u;
                else
                    continue;
            }
            const double centerX = (static_cast<double>(slot.TileX) + 0.5) * tileSpan;
            const double centerZ = (static_cast<double>(slot.TileZ) + 0.5) * tileSpan;
            const double dx = centerX - desc.AnchorPositionWS.X;
            const double dz = centerZ - desc.AnchorPositionWS.Z;
            m_QueuedScratch.push_back(QueuedTileCandidate{r, s, dx * dx + dz * dz, priority, needsReplacement});
        }
    }
    if (m_QueuedScratch.empty())
        return;

    if (desc.PrepareSample != nullptr && !desc.PrepareSample(desc.SampleUserData))
        return;

    // Blocking trailing Ring 1 tiles build first, then Ring 0, then remaining Ring 1; nearest tiles first.
    for (size_t i = 1u; i < m_QueuedScratch.size(); ++i)
    {
        const QueuedTileCandidate key = m_QueuedScratch[i];
        size_t j = i;
        while (j > 0u)
        {
            const QueuedTileCandidate& prev = m_QueuedScratch[j - 1u];
            const bool keyBeforePrev = (key.Priority != prev.Priority) ? (key.Priority < prev.Priority)
                                                                       : (key.DistanceSq < prev.DistanceSq);
            if (!keyBeforePrev)
                break;
            m_QueuedScratch[j] = prev;
            --j;
        }
        m_QueuedScratch[j] = key;
    }

    const uint64_t capBytes = m_MemoryCapBytes;
    const uint32_t maxTiles = kMaxTiles;
    uint32_t buildsScheduled = 0u;
    bool blockedByBudget = false;
    uint64_t blockedEffectiveBytes = 0u;
    uint64_t blockedEstUncompacted = 0u;
    uint64_t blockedEstCompacted = 0u;

    for (const QueuedTileCandidate& candidate : m_QueuedScratch)
    {
        if (buildsScheduled >= maxBuilds)
            break;
        if (!candidate.IsReplacement && m_LiveBlasCount >= maxTiles)
            break;

        // Enforce strict transient VRAM ceiling across live BLASes, in-flight compactions, and deferred destroys.
        const uint64_t estUncompacted = m_LastUncompactedTileBytes;
        const uint64_t estCompacted =
            (m_LastCompactedTileBytes > 0u) ? m_LastCompactedTileBytes : estUncompacted;
        const uint64_t effectiveBytes = ComputeEffectiveTerrainBlasBytes();
        if (estUncompacted > 0u && (effectiveBytes + estUncompacted + estCompacted) > capBytes)
        {
            blockedByBudget = true;
            blockedEffectiveBytes = effectiveBytes;
            blockedEstUncompacted = estUncompacted;
            blockedEstCompacted = estCompacted;
            break;
        }

        StagingSlot* staging = nullptr;
        for (StagingSlot& s : m_StagingSlots)
        {
            if (!s.InUse && s.Ring.GetBuffer().IsValid() && s.Ring.GetBasePtr() != nullptr)
            {
                staging = &s;
                break;
            }
        }
        if (!staging)
            break;

        TileSlot& tile = m_Rings[candidate.RingIndex][candidate.SlotIndex];
        const double cellSize = tile.CellSizeMeters;
        const double tileSpan = static_cast<double>(kTileCellsPerSide) * cellSize;
        const double tileOriginX = static_cast<double>(tile.TileX) * tileSpan;
        const double tileOriginZ = static_cast<double>(tile.TileZ) * tileSpan;

        // The BLAS takes only cells with an area: cells clamped onto the terrain's edge are never hit.
        const GITerrainTileCellRect cells =
            ComputeTileCellRect(tileOriginX, tileOriginZ, cellSize, desc.FootprintBounds);
        assert(!cells.IsEmpty() && "a tile without a cell of any area is never desired");
        const bool wholeRows = cells.MinX == 0u && cells.MaxX == kTileCellsPerSide;
        if (!wholeRows && !EnsureStagingIndexRing(*staging))
            break;

        const double centerSampleX = desc.FootprintBounds.Valid
                                         ? std::clamp(tileOriginX + 0.5 * tileSpan, desc.FootprintBounds.MinX,
                                                      desc.FootprintBounds.MaxX)
                                         : (tileOriginX + 0.5 * tileSpan);
        const double centerSampleZ = desc.FootprintBounds.Valid
                                         ? std::clamp(tileOriginZ + 0.5 * tileSpan, desc.FootprintBounds.MinZ,
                                                      desc.FootprintBounds.MaxZ)
                                         : (tileOriginZ + 0.5 * tileSpan);
        const double rawCenterY = desc.SampleHeight(centerSampleX, centerSampleZ, desc.SampleUserData);
        if (!std::isfinite(rawCenterY))
        {
            tile.Unbuildable = true;
            continue;
        }

        const double tileBaseY =
            std::floor(rawCenterY / Mathematics::kWorldSectorSize + 0.5) * Mathematics::kWorldSectorSize;
        const Mathematics::WorldPosition tileOriginWS{tileOriginX, tileBaseY, tileOriginZ};
        if (!IsWithinPackedWorldBounds(tileOriginWS))
        {
            tile.Unbuildable = true;
            continue;
        }

        Mathematics::Vector3Int tileSector{};
        Mathematics::Vector3 tileLocalOrigin{};
        tileOriginWS.ToSector(tileSector, tileLocalOrigin);
        if (!IsWithinPackedSectorBounds(tileSector))
        {
            tile.Unbuildable = true;
            continue;
        }

        auto* vertices = static_cast<Mathematics::Vector3*>(staging->Ring.GetBasePtr());
        bool anyNonFiniteSample = false;
        for (uint32_t iz = 0u; iz < kTileVertsPerSide && !anyNonFiniteSample; ++iz)
        {
            const double wz = ClampedTileLine(tileOriginZ, iz, cellSize, desc.FootprintBounds.MinZ,
                                              desc.FootprintBounds.MaxZ, desc.FootprintBounds.Valid);
            const float localZ = static_cast<float>(wz - tileOriginZ);
            for (uint32_t ix = 0u; ix < kTileVertsPerSide; ++ix)
            {
                const double wx = ClampedTileLine(tileOriginX, ix, cellSize, desc.FootprintBounds.MinX,
                                                  desc.FootprintBounds.MaxX, desc.FootprintBounds.Valid);
                const double sampledY = desc.SampleHeight(wx, wz, desc.SampleUserData);
                if (!std::isfinite(sampledY))
                {
                    anyNonFiniteSample = true;
                    break;
                }
                vertices[iz * kTileVertsPerSide + ix] = Mathematics::Vector3(
                    static_cast<float>(wx - tileOriginX), static_cast<float>(sampledY - tileBaseY), localZ);
            }
        }
        if (anyNonFiniteSample)
        {
            tile.Unbuildable = true;
            continue;
        }

        if (candidate.RingIndex == 0u && tile.StitchEdgeMask != 0u)
            ApplyRing0SeamStitch(vertices, tile.StitchEdgeMask);

        m_Device->FlushMappedRange(staging->Ring.GetBuffer(), 0u, kTileVertexBufferBytes);

        Rendering::BlasTriangleGeometry geom{};
        geom.VertexAddress = staging->DeviceAddress;
        geom.VertexStrideBytes = static_cast<uint32_t>(sizeof(Mathematics::Vector3));
        geom.FirstVertex = 0u;
        geom.MaxVertex = kTileVertexCount - 1u;
        geom.IndexKind = Rendering::IndexType::Uint16;
        constexpr uint32_t kIndicesPerCell = 6u;
        if (wholeRows)
        {
            // The shared buffer lists cells row by row, so whole rows are one contiguous range of it.
            geom.IndexAddress = m_SharedIndexBufferAddress;
            geom.FirstIndex = cells.MinZ * kTileCellsPerSide * kIndicesPerCell;
            geom.IndexCount = (cells.MaxZ - cells.MinZ) * kTileCellsPerSide * kIndicesPerCell;
        }
        else
        {
            auto* indices = static_cast<uint16_t*>(staging->IndexRing.GetBasePtr());
            geom.IndexAddress = staging->IndexAddress;
            geom.FirstIndex = 0u;
            geom.IndexCount = WriteTileCellIndices(indices, cells);
            m_Device->FlushMappedRange(staging->IndexRing.GetBuffer(), 0u,
                                       static_cast<uint64_t>(geom.IndexCount) * sizeof(uint16_t));
        }

        const uint64_t bytesBefore = backend->GetTotalBlasMemoryBytes();
        const Rendering::AccelerationStructureHandle handle = backend->CreateBlas(Rendering::BlasDesc{
            geom, Rendering::BlasBuildFlags::AllowCompaction, TileBlasDebugName(candidate.RingIndex)});
        if (!handle.IsValid())
        {
            Logger::Log::Warning("GITerrainBlasRings: BLAS allocation failed for ring {} tile ({}, {})",
                                 candidate.RingIndex, tile.TileX, tile.TileZ);
            break;
        }
        const uint64_t bytesAfter = backend->GetTotalBlasMemoryBytes();
        const uint64_t blasBytes = (bytesAfter >= bytesBefore) ? (bytesAfter - bytesBefore) : 0u;

        if (!backend->ReserveBlasScratch(handle, Rendering::BlasBuildMode::Build))
        {
            backend->DestroyBlas(handle);
            RecordDestroyedBlasBytes(blasBytes);
            Logger::Log::Warning("GITerrainBlasRings: scratch reservation failed for ring {} tile ({}, {})",
                                 candidate.RingIndex, tile.TileX, tile.TileZ);
            break;
        }

        Mathematics::Matrix4x4 sectorMatrix = Mathematics::Matrix4x4::Identity();
        sectorMatrix[3][0] = tileLocalOrigin.x;
        sectorMatrix[3][1] = tileLocalOrigin.y;
        sectorMatrix[3][2] = tileLocalOrigin.z;
        uint32_t packedSector[2] = {0u, 0u};
        Rendering::PackSector(tileSector.x, tileSector.y, tileSector.z, packedSector[0], packedSector[1]);

        if (candidate.IsReplacement)
        {
            tile.PendingReplacementBlas = handle;
            tile.PendingReplacementBlasAddress = backend->GetBlasDeviceAddress(handle);
            tile.PendingReplacementBlasBytes = blasBytes;
            tile.PendingSectorLocalMatrix = sectorMatrix;
            tile.PendingSectorPacked[0] = packedSector[0];
            tile.PendingSectorPacked[1] = packedSector[1];
            tile.Dirty = false;
        }
        else
        {
            tile.SectorLocalMatrix = sectorMatrix;
            tile.SectorPacked[0] = packedSector[0];
            tile.SectorPacked[1] = packedSector[1];
            tile.Blas = handle;
            tile.BlasAddress = backend->GetBlasDeviceAddress(handle);
            tile.BlasBytes = blasBytes;
            tile.IsCompacted = false;
            tile.Compaction = CompactionState::NotStarted;
            tile.Dirty = false;
            tile.State = TileState::BuildPending;
        }
        tile.ConfirmPayloadSlot = payloadSlot;
        tile.ConfirmFrameStamp = m_FrameClock;

        ++m_LiveBlasCount;
        m_TotalTerrainBlasBytes += blasBytes;
        m_UncompactedTerrainBlasBytes += blasBytes;
        m_LastUncompactedTileBytes = std::max(m_LastUncompactedTileBytes, blasBytes);
        ++m_TotalBlasCreates;
        ++m_TotalTileBuilds;

        staging->InUse = true;
        staging->UsedFrame = m_FrameClock;
        staging->SubmittedFramePtr = &frame;
        staging->SubmittedFrameIndex = frame.FrameIndex();
        staging->ConfirmPayloadSlot = payloadSlot;
        staging->ConfirmFrameStamp = m_FrameClock;
        staging->TokenLatched = false;
        staging->ReleaseToken = {};

        payload.Handles[payload.BuildCount] = handle;
        payload.Geometries[payload.BuildCount] = geom;
        ++payload.BuildCount;
        ++buildsScheduled;
    }

    if (buildsScheduled > 0u)
    {
        m_LoggedBudgetStall = false;
        m_Ring0HoldBudgetStalled = false;
    }
    else if (blockedByBudget && CountInFlightCompactions() == 0u && m_PendingDestroyedBlasBytes == 0u &&
             !HasAnyBuildInFlight())
    {
        if (ring0ShiftPending)
            m_Ring0HoldBudgetStalled = true;
        if (!m_LoggedBudgetStall)
        {
            m_LoggedBudgetStall = true;
            constexpr double kMiB = 1024.0 * 1024.0;
            Logger::Log::Warning(
                "GITerrainBlasRings: memory budget stalled with {}/{} tiles live ({:.2f}/{:.2f} MiB cap; "
                "measured tile {:.2f} MiB uncompacted, {:.2f} MiB compacted). "
                "Raise GITerrainBlasRings::kMemoryCapBytes or reduce tile count so all desired tiles fit plus one transient build.",
                m_LiveBlasCount, maxTiles, static_cast<double>(blockedEffectiveBytes) / kMiB,
                static_cast<double>(capBytes) / kMiB, static_cast<double>(blockedEstUncompacted) / kMiB,
                static_cast<double>(blockedEstCompacted) / kMiB);
        }
    }
}

void GITerrainBlasRings::RebuildTlasRows(const Mathematics::Vector3Int& anchorSector)
{
    if (!m_TlasRowsDirty && m_HasLastAnchorSector && anchorSector == m_LastAnchorSector)
        return;

    const bool ring0ShiftPending = IsRing0ShiftPending();
    m_TlasRows.clear();
    for (uint32_t r = 0u; r < kRingCount; ++r)
    {
        for (uint32_t s = 0u; s < kRingSlotsPerRing; ++s)
        {
            const TileSlot& slot = m_Rings[r][s];
            if (slot.State != TileState::Ready || !slot.Blas.IsValid() || slot.BlasAddress == 0u)
                continue;
            if (r == 1u && ring0ShiftPending && slot.Desired)
            {
                const int64_t r0MinX = slot.TileX * 2;
                const int64_t r0MinZ = slot.TileZ * 2;
                const bool overlapsHeldRing0 =
                    (r0MinX + 1 >= m_Ring0BaseX && r0MinX < m_Ring0BaseX + static_cast<int64_t>(kRingGridSide) &&
                     r0MinZ + 1 >= m_Ring0BaseZ && r0MinZ < m_Ring0BaseZ + static_cast<int64_t>(kRingGridSide));
                if (overlapsHeldRing0)
                    continue;
            }

            const Mathematics::Matrix4x4 relative = ComposeModelMatrixRelativeTo(
                slot.SectorLocalMatrix, slot.SectorPacked[0], slot.SectorPacked[1], anchorSector);
            if (!IsFiniteTransform(relative))
                continue;

            Rendering::TlasInstanceData row{};
            GITraceSceneService::WriteTlasTransform3x4(relative, row);
            row.CustomIndexAndMask = EncodeTileCustomIndex(r, s) | (kGITraceMaskTerrain << 24);
            row.SbtOffsetAndFlags = Rendering::kTlasInstanceFlagTriangleFacingCullDisable << 24;
            row.BlasAddress = slot.BlasAddress;
            m_TlasRows.push_back(row);
        }
    }

    m_LastAnchorSector = anchorSector;
    m_HasLastAnchorSector = true;
    m_TlasRowsDirty = false;
}

bool GITerrainBlasRings::Tick(Rendering::RenderGraph::RGFrame& frame, const TickDesc& desc)
{
    ++m_FrameClock;
    DrainRetiredBuffers();
    DrainPendingDestroyedBlas();
    ReleaseCompletedStagingSlots();

    Rendering::IAccelerationStructureBackend* backend = ResolveBackend();
    ConfirmExecutedBuilds(backend);
    RetireCoveredRing1HoleTiles(backend);

    if (!m_Claimed || !m_Device)
    {
        if (m_LiveBlasCount > 0u || m_StagingBufferBytes > 0u || m_SharedIndexBufferBytes > 0u)
            ReleaseGpuResources(/*immediate=*/!HasAnyStagingSlotInUse());
        m_TlasRows.clear();
        return false;
    }

    if (!backend || !desc.SampleHeight)
    {
        m_TlasRows.clear();
        return false;
    }

    if (!IsWithinPackedWorldBounds(desc.AnchorPositionWS) || !IsWithinPackedSectorBounds(desc.AnchorSector))
        return !m_TlasRows.empty();

    const double baseCellSize =
        (std::isfinite(desc.BaseCellSizeMeters) && desc.BaseCellSizeMeters > 0.0f)
            ? static_cast<double>(desc.BaseCellSizeMeters)
            : 1.0;

    if (!EnsureSharedBuffers())
        return !m_TlasRows.empty();

    if (desc.InvalidateAllTiles)
    {
        InvalidateAll();
    }
    else
    {
        for (const GITerrainWorldRect& rect : desc.DirtyWorldRects)
            InvalidateWorldRect(rect.MinX, rect.MinZ, rect.MaxX, rect.MaxZ);
    }

    UpdateRingWindows(backend, desc.AnchorPositionWS, baseCellSize, desc.FootprintBounds);
    RetireCoveredRing1HoleTiles(backend);
    AdvanceCompactions(backend, m_MemoryCapBytes);

    const uint32_t payloadSlot = static_cast<uint32_t>(m_FrameClock % kPassPayloadRingSlots);
    PassPayload& payload = m_PassPayloads[payloadSlot];
    payload.Backend = backend;
    payload.BuildCount = 0u;
    payload.RecordCompaction = false;
    payload.FrameStamp = m_FrameClock;
    payload.Executed.store(false, std::memory_order_release);
    payload.Cancelled.store(false, std::memory_order_release);

    BuildQueuedTiles(backend, frame, desc, baseCellSize, payload, payloadSlot);

    // When SceneAS is present, SceneAS.BlasCompact runs after TickPublished and records the shared compaction queue.
    const bool recordLocalCompaction = (m_SceneAS == nullptr) && backend->HasPendingCompactionWork();
    if (payload.BuildCount > 0u || recordLocalCompaction)
    {
        payload.RecordCompaction = recordLocalCompaction;
        PassPayload* payloadPtr = &payload;
        std::shared_ptr<std::atomic<bool>> alive = m_Alive;
        const char* passName = (payload.BuildCount > 0u) ? "GI.TerrainBlas.Build" : "GI.TerrainBlas.Compact";
        frame.AddPass(passName, Rendering::PassPhase::kEarlySetup, SetupTerrainAsPass,
                      [payloadPtr, alive](Rendering::RenderGraph::RGContext& ctx)
                      { ExecuteTerrainAsPass(payloadPtr, alive, ctx); });
    }

    RebuildTlasRows(desc.AnchorSector);
    return !m_TlasRows.empty();
}

}  // namespace GameEngine::Engine::Renderer
