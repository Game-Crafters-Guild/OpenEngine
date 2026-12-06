#include "ScatterStatsReadback.h"

#include <cstring>
#include <utility>

namespace GameEngine
{
namespace Rendering
{

ScatterStatsReadback::ScatterStatsReadback(IDevice* device) : m_Device(device) {}

bool ScatterStatsReadback::Ensure(uint32_t rowBytes, uint32_t cursorCapacity)
{
    if (m_Ring.IsInitialized())
        return true;
    if (!m_Device)
        return false;
    m_RowBytes = rowBytes;
    BufferDesc slot{};
    slot.size        = RowsRegionBytes() + static_cast<size_t>(cursorCapacity) * sizeof(uint32_t);
    slot.usage       = static_cast<uint32_t>(BufferUsage::TransferDst);
    slot.memoryUsage = BufferMemoryUsage::Readback;
    slot.debugName   = "GPUDrawStream.StatsReadback";
    if (!m_Ring.Init(m_Device, slot,
                     m_Device->GetFramesInFlight() + RenderGraph::RGReadbackRing<uint64_t>::kSlotsPastFramesInFlight))
        return false;
    m_RowsCopy.resize(RowsRegionBytes(), 0u);
    m_CursorsCopy.resize(cursorCapacity, 0u);
    return true;
}

void ScatterStatsReadback::Retire(uint32_t framesLeft)
{
    if (m_Ring.IsInitialized())
        m_RetiredRings.push_back({std::move(m_Ring), framesLeft});
    m_Ring          = {};
    m_FrameSlot       = BufferHandle{};
    m_FrameSlotOpened = false;
    // A record whose slot lived in the retired ring can never complete.
    while (!m_Records.empty())
        RecycleOldestRecord();
}

void ScatterStatsReadback::TickRetired()
{
    for (auto it = m_RetiredRings.begin(); it != m_RetiredRings.end();)
    {
        if (--it->framesLeft == 0u)
        {
            it->ring.Destroy(m_Device);
            it = m_RetiredRings.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void ScatterStatsReadback::Destroy()
{
    m_Ring.Destroy(m_Device);
    for (RetiredRing& retired : m_RetiredRings)
        retired.ring.Destroy(m_Device);
    Forget();
}

void ScatterStatsReadback::Forget()
{
    // A null device forgets the handles without a destroy.
    m_Ring.Destroy(nullptr);
    for (RetiredRing& retired : m_RetiredRings)
        retired.ring.Destroy(nullptr);
    m_RetiredRings.clear();
    m_RowBytes = 0;
    m_FrameSlot       = BufferHandle{};
    m_FrameSlotOpened = false;
    m_FrameBindings.clear();
    m_FrameCopies.clear();
    m_FrameUnobservableTailSlices = 0;
    m_Records.clear();
    m_RowsCopy.clear();
    m_CursorsCopy.clear();
    m_Reading.clear();
    m_HasReading = false;
    m_ReadingFrame = 0;
    m_ReadingRecomputeCount = 0;
    m_ReadingUnobservableTailSlices = 0;
    m_ReadingTripwire = Tripwire{};
    m_ReadingTripwireSlices.clear();
}

BufferHandle ScatterStatsReadback::OpenFrame(const RenderGraph::RGFrame& frame, uint64_t frameNumber)
{
    if (!m_FrameSlotOpened)
    {
        m_FrameSlot       = m_Ring.BeginWrite(frame, frameNumber);
        m_FrameSlotOpened = true;
    }
    return m_FrameSlot;
}

void ScatterStatsReadback::AddCopy(const RenderGraph::RGFrame& frame, const CopyRange& copy)
{
    m_Ring.JoinWrite(frame, m_FrameSlot);
    m_FrameCopies.push_back(copy);
}

void ScatterStatsReadback::CloseFrame(uint64_t frameNumber, uint64_t recomputeCount)
{
    if (m_FrameSlot.IsValid())
    {
        // The record takes this frame's vectors; this frame takes a spare record's empty ones.
        FrameRecord record{};
        if (!m_SpareRecords.empty())
        {
            record = std::move(m_SpareRecords.back());
            m_SpareRecords.pop_back();
        }
        record.frame                  = frameNumber;
        record.recomputeCount         = recomputeCount;
        record.unobservableTailSlices = m_FrameUnobservableTailSlices;
        std::swap(record.bindings, m_FrameBindings);
        std::swap(record.copies, m_FrameCopies);
        // Until the first record comes back, the next frame's vectors start at this frame's sizes.
        m_FrameBindings.reserve(record.bindings.size());
        m_FrameCopies.reserve(record.copies.size());
        m_Records.push_back(std::move(record));
    }
    m_FrameBindings.clear();
    m_FrameCopies.clear();
    m_FrameUnobservableTailSlices = 0;
    m_FrameSlot       = BufferHandle{};
    m_FrameSlotOpened = false;

    // A slot the ring dropped leaves its record waiting; such a record is
    // older than every slot the ring still holds, so the bound drops it.
    const size_t maxRecords = static_cast<size_t>(m_Ring.Count()) + 1u;
    while (m_Records.size() > maxRecords)
        RecycleOldestRecord();
    m_Ring.SettlePreviousAppFrame();
}

void ScatterStatsReadback::RecycleOldestRecord()
{
    FrameRecord oldest = std::move(m_Records.front());
    m_Records.erase(m_Records.begin());
    oldest.bindings.clear();
    oldest.copies.clear();
    m_SpareRecords.push_back(std::move(oldest));
}

bool ScatterStatsReadback::ReduceCompleted()
{
    if (!m_Device)
        return false;
    // Walk the completed slots in frame order: each one's copies go into the
    // CPU copies before any later frame reads them. Completion is in submission
    // order, so the walk stops at the first slot still in flight.
    bool completed = false;
    for (;;)
    {
        uint64_t slotFrame = 0;
        const void* slot = m_Ring.MapOldestReady(m_Device, &slotFrame);
        if (!slot)
            break;
        // A record older than the slot lost its own slot (its write never
        // submitted): its copies never ran, so it is skipped.
        while (!m_Records.empty() && m_Records.front().frame < slotFrame)
            RecycleOldestRecord();
        if (!m_Records.empty() && m_Records.front().frame == slotFrame)
        {
            ApplyCopies(slot, m_Records.front().copies);
            // The newest completed record swaps into place; the one it replaces becomes a spare.
            std::swap(m_NewestCompleted, m_Records.front());
            RecycleOldestRecord();
            completed = true;
        }
        m_Ring.Unmap(m_Device);
    }
    if (completed)
        Reduce(m_NewestCompleted);
    return completed;
}

void ScatterStatsReadback::ApplyCopies(const void* slot, const std::vector<CopyRange>& copies)
{
    const auto* bytes = static_cast<const uint8_t*>(slot);
    const size_t rowBytes = m_RowBytes;
    const size_t cursorRegion = RowsRegionBytes();
    for (const CopyRange& c : copies)
    {
        const size_t rowsBegin = static_cast<size_t>(c.statsBase) * rowBytes;
        const size_t rowsSize  = static_cast<size_t>(c.statsRows) * rowBytes;
        if (rowsBegin + rowsSize <= m_RowsCopy.size())
            std::memcpy(m_RowsCopy.data() + rowsBegin, bytes + rowsBegin, rowsSize);
        if (static_cast<size_t>(c.cursorBase) + c.cursorCount <= m_CursorsCopy.size())
            std::memcpy(m_CursorsCopy.data() + c.cursorBase,
                        bytes + cursorRegion + static_cast<size_t>(c.cursorBase) * sizeof(uint32_t),
                        static_cast<size_t>(c.cursorCount) * sizeof(uint32_t));
    }
}

void ScatterStatsReadback::Reduce(const FrameRecord& record)
{
    // drawnTriangles comes from the slice's stats row; passedCasters sums its cursors (the
    // DrawIndexedIndirectCount counts). The tripwire sums the real slices only.
    m_Reading.clear();
    m_Reading.reserve(record.bindings.size());
    m_ReadingTripwire = Tripwire{};
    m_ReadingTripwireSlices.clear();
    const size_t rowBytes = m_RowBytes;
    const bool hasLevelCounts = rowBytes >= sizeof(GPUDrawStreamBuilder::ScatterSliceStats)
                                                + sizeof(GPUDrawStreamBuilder::ScatterSliceLevelStats);
    const size_t cursorCount = m_CursorsCopy.size();
    for (const SliceBinding& b : record.bindings)
    {
        uint32_t passedCasters = 0;
        if (static_cast<size_t>(b.cursorBase) + b.batchCount <= cursorCount)
            for (uint32_t k = 0; k < b.batchCount; ++k)
                passedCasters += m_CursorsCopy[b.cursorBase + k];
        // A fading instance's pair is in the tail rows, so they join the sum. They are
        // also kept apart: a populated tail row is the live-fade signal of the elision
        // suppression.
        uint32_t tailRecords = 0;
        if (b.tailCursorBase != 0u
            && static_cast<size_t>(b.tailCursorBase) + b.batchCount <= cursorCount)
            for (uint32_t k = 0; k < b.batchCount; ++k)
                tailRecords += m_CursorsCopy[b.tailCursorBase + k];
        passedCasters += tailRecords;

        SliceStat s{};
        s.frame         = record.frame;
        s.viewId        = b.viewId;
        s.cascadeIndex  = b.cascadeIndex;
        s.phase         = b.phase;
        s.passedCasters = passedCasters;
        s.tailRecords   = tailRecords;
        if (b.statsIndex < GPUDrawStreamBuilder::kStatsSliceCapacity)
        {
            const uint8_t* rowStart = m_RowsCopy.data() + static_cast<size_t>(b.statsIndex) * rowBytes;
            GPUDrawStreamBuilder::ScatterSliceStats row{};
            std::memcpy(&row, rowStart, sizeof(row));
            s.drawnTriangles = row.drawnTriangles;
            s.lodChanges     = row.lodChanges;
            if (hasLevelCounts)
            {
                GPUDrawStreamBuilder::ScatterSliceLevelStats levels{};
                std::memcpy(&levels, rowStart + sizeof(row), sizeof(levels));
                s.sizeCulled        = levels.sizeCulled;
                s.instancesPerLevel = levels.instancesPerLevel;
            }
            m_ReadingTripwire.tableMisses += row.tableMisses;
            m_ReadingTripwire.overflows   += row.overflows;
            if (row.tableMisses != 0u || row.overflows != 0u)
                m_ReadingTripwireSlices.push_back(
                    {b.viewId, b.cascadeIndex, b.phase, row.tableMisses, row.overflows});
        }
        m_Reading.push_back(s);
    }
    m_ReadingFrame = record.frame;
    m_ReadingRecomputeCount = record.recomputeCount;
    m_ReadingUnobservableTailSlices = record.unobservableTailSlices;
    m_HasReading = true;
}

} // namespace Rendering
} // namespace GameEngine
