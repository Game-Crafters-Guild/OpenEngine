#include "ScatterStatsReadback.h"

#include <cstring>
#include <utility>

namespace GameEngine
{
namespace Rendering
{

ScatterStatsReadback::ScatterStatsReadback(IDevice* device) : m_Device(device) {}

bool ScatterStatsReadback::Ensure(uint32_t rowBytes)
{
    if (m_Ring.IsInitialized())
        return true;
    if (!m_Device)
        return false;
    m_RowBytes = rowBytes;
    BufferDesc slot{};
    slot.size        = RowsRegionBytes();
    slot.usage       = static_cast<uint32_t>(BufferUsage::TransferDst);
    slot.memoryUsage = BufferMemoryUsage::Readback;
    slot.debugName   = "GPUDrawStream.StatsReadback";
    if (!m_Ring.Init(m_Device, slot,
                     m_Device->GetFramesInFlight() + RenderGraph::RGReadbackRing<uint64_t>::kSlotsPastFramesInFlight))
        return false;
    m_RowsCopy.resize(RowsRegionBytes(), 0u);
    return true;
}

void ScatterStatsReadback::Destroy()
{
    m_Ring.Destroy(m_Device);
    Forget();
}

void ScatterStatsReadback::Forget()
{
    // A null device forgets the handles without a destroy.
    m_Ring.Destroy(nullptr);
    m_RowBytes = 0;
    m_FrameSlot       = BufferHandle{};
    m_FrameSlotOpened = false;
    m_FrameBindings.clear();
    m_FrameCopies.clear();
    m_FrameUnobservableTailSlices = 0;
    m_Records.clear();
    m_RowsCopy.clear();
    m_Reading.clear();
    m_ReadingLevels.clear();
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

void ScatterStatsReadback::DropStaticCount(uint32_t statsIndex)
{
    for (SliceBinding& binding : m_FrameBindings)
    {
        if (binding.statsIndex == statsIndex)
        {
            binding.splitsCasterClasses = false;
            return;
        }
    }
}

void ScatterStatsReadback::DeferSlice(uint32_t statsIndex)
{
    // Bindings follow publish order, not stats-row order. Overflow rows have no binding.
    for (SliceBinding& binding : m_FrameBindings)
    {
        if (binding.statsIndex == statsIndex)
        {
            binding.deferred = true;
            return;
        }
    }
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
    // CPU copy before any later frame reads them. Completion is in submission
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
    for (const CopyRange& c : copies)
    {
        const size_t rowsBegin = static_cast<size_t>(c.statsBase) * rowBytes;
        const size_t rowsSize  = static_cast<size_t>(c.statsRows) * rowBytes;
        if (rowsBegin + rowsSize <= m_RowsCopy.size())
            std::memcpy(m_RowsCopy.data() + rowsBegin, bytes + rowsBegin, rowsSize);
    }
}

void ScatterStatsReadback::Reduce(const FrameRecord& record)
{
    // Each slice reads its own stats row. The tripwire sums the real slices only.
    m_Reading.clear();
    m_Reading.reserve(record.bindings.size());
    m_ReadingTripwire = Tripwire{};
    m_ReadingTripwireSlices.clear();
    const size_t rowBytes = m_RowBytes;
    // Only the stats variant's rows hold level counts; without them the level array stays empty.
    const bool hasLevelCounts = rowBytes >= sizeof(GPUDrawStreamBuilder::ScatterSliceStats) + sizeof(LevelStats);
    m_ReadingLevels.clear();
    if (hasLevelCounts)
        m_ReadingLevels.reserve(record.bindings.size());
    for (const SliceBinding& b : record.bindings)
    {
        SliceStat s{};
        s.frame         = record.frame;
        s.viewId        = b.viewId;
        s.cascadeIndex  = b.cascadeIndex;
        s.phase         = b.phase;
        s.deferred      = b.deferred;
        LevelStats levels{};
        if (b.statsIndex < GPUDrawStreamBuilder::kStatsSliceCapacity)
        {
            const uint8_t* rowStart = m_RowsCopy.data() + static_cast<size_t>(b.statsIndex) * rowBytes;
            GPUDrawStreamBuilder::ScatterSliceStats row{};
            std::memcpy(&row, rowStart, sizeof(row));
            s.drawnTriangles = row.drawnTriangles;
            s.lodChanges     = row.lodChanges;
            // The pair of a fading instance is in the tail rows. The tail count is also kept apart: a populated
            // tail is the live-fade signal of the elision suppression.
            s.passedCasters = row.headRecords + row.tailRecords;
            s.tailRecords   = row.tailRecords;
            if (b.splitsCasterClasses)
                s.staticCasters = row.staticRecords;
            if (hasLevelCounts)
                std::memcpy(&levels, rowStart + sizeof(row), sizeof(levels));
            m_ReadingTripwire.tableMisses += row.tableMisses;
            m_ReadingTripwire.overflows   += row.overflows;
            if (row.tableMisses != 0u || row.overflows != 0u)
                m_ReadingTripwireSlices.push_back(
                    {b.viewId, b.cascadeIndex, b.phase, row.tableMisses, row.overflows});
        }
        m_Reading.push_back(s);
        if (hasLevelCounts)
            m_ReadingLevels.push_back(levels);
    }
    m_ReadingFrame = record.frame;
    m_ReadingRecomputeCount = record.recomputeCount;
    m_ReadingUnobservableTailSlices = record.unobservableTailSlices;
    m_HasReading = true;
}

} // namespace Rendering
} // namespace GameEngine
