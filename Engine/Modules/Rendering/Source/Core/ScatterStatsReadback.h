#pragma once

#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/RenderGraph/RGReadbackRing.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

// The scatter's per-slice statistics from GPU to CPU: one readback slot per app frame, applied in
// frame order to CPU copies, and the newest completed frame reduced into the reading. Render thread only.
class ScatterStatsReadback
{
  public:
    using SliceStat = GPUDrawStreamBuilder::ShadowArcSliceStat;
    using Tripwire  = GPUDrawStreamBuilder::ScatterStats;

    // One slice of a scatter call: which stats row it wrote and which cursor entries hold its
    // passed-caster counts.
    struct SliceBinding
    {
        uint32_t viewId       = 0;
        uint8_t  cascadeIndex = GPUDrawStreamBuilder::kCascadeIndexNone;
        uint8_t  phase        = 0;
        uint32_t statsIndex   = 0; // row in the per-slice stats array
        uint32_t cursorBase   = 0; // element offset into cursors[] for this slice
        uint32_t batchCount   = 0; // cursor entries to sum for passed-casters
        // Element offset of this slice's TAIL row cursors; 0 = no tail region.
        // Summed alongside the head so passed-casters keeps counting every
        // record the slice emitted, fading pairs included.
        uint32_t tailCursorBase = 0;
    };

    // The stats rows and cursors one executed scatter call copies into its frame's slot.
    struct CopyRange
    {
        uint32_t statsBase   = 0; // first row
        uint32_t statsRows   = 0;
        uint32_t cursorBase  = 0; // first cursor element
        uint32_t cursorCount = 0;
    };

    // A slice whose row recorded a table miss or an overflow, for the tripwire log.
    struct TripwireSliceHit
    {
        uint32_t viewId       = 0;
        uint8_t  cascadeIndex = GPUDrawStreamBuilder::kCascadeIndexNone;
        uint8_t  phase        = 0;
        uint32_t tableMisses  = 0;
        uint32_t overflows    = 0;
    };

    explicit ScatterStatsReadback(IDevice* device);

    // Creates the slots for rows of `rowBytes` and `cursorCapacity` cursors, and sizes the CPU
    // copies. A no-op while the slots exist. False when the slots cannot be created.
    bool Ensure(uint32_t rowBytes, uint32_t cursorCapacity);
    bool IsReady() const { return m_Ring.IsInitialized(); }
    // Hands the slots to the retired list for `framesLeft` frames (an in-flight copy may still
    // target them) and drops every frame that waits for one of them.
    void Retire(uint32_t framesLeft);
    // Counts the retired slots down and destroys those whose copies have retired.
    void TickRetired();
    // Destroys every slot buffer, then forgets all state.
    void Destroy();
    // Forgets all state without a destroy: the buffers are destroyed already or died with the device.
    void Forget();

    // The slot this app frame's executed calls copy into, opened on the first call of the frame.
    // Invalid when no slot was free.
    BufferHandle OpenFrame(const RenderGraph::RGFrame& frame, uint64_t frameNumber);
    void AddBinding(const SliceBinding& binding) { m_FrameBindings.push_back(binding); }
    // A tail-capable slice whose stats row fell past the capacity: its tail cursors are
    // unreadable, so a reduce of this frame reports the crossfade census invalid.
    void AddUnobservableTailSlice() { ++m_FrameUnobservableTailSlices; }
    // A copy that `frame` records into this app frame's slot. The frame joins the slot's write, so
    // the slot is read only after the submissions of every frame that copied into it have completed.
    void AddCopy(const RenderGraph::RGFrame& frame, const CopyRange& copy);
    // Keeps this frame's bindings and copies until its slot completes, and drops a slot that a
    // frame which wrote it did not submit. Call at the start of the next app frame.
    // `recomputeCount` is the scatter recompute count after every dispatch of this frame.
    void CloseFrame(uint64_t frameNumber, uint64_t recomputeCount);
    // Call after each frame's submission: the slot that frame wrote takes its token.
    void OnFrameSubmitted(const RenderGraph::RGFrame& frame, const IDevice::GpuSyncToken& token)
    {
        m_Ring.OnFrameSubmitted(frame, token);
    }

    // Applies every completed slot in frame order and reduces the newest completed frame into the
    // reading. True when a frame newer than the reading was reduced.
    bool ReduceCompleted();

    bool HasReading() const { return m_HasReading; }
    // The BeginArenaFrame count of the frame the reading describes; valid while HasReading.
    uint64_t ReadingFrame() const { return m_ReadingFrame; }
    // The scatter recompute count after the reading's frame, however late the reading arrived.
    uint64_t ReadingRecomputeCount() const { return m_ReadingRecomputeCount; }
    // Tail-capable slices of the reading's frame that have no stats row.
    uint32_t ReadingUnobservableTailSlices() const { return m_ReadingUnobservableTailSlices; }
    const std::vector<SliceStat>& Reading() const { return m_Reading; }
    // Tripwire counters summed over the reading's real slices.
    const Tripwire& ReadingTripwire() const { return m_ReadingTripwire; }
    const std::vector<TripwireSliceHit>& ReadingTripwireSlices() const { return m_ReadingTripwireSlices; }

  private:
    // One finished app frame waiting for its slot to complete, oldest first. A frame with no slot
    // has no record: it produces no reading, and the previous reading stays.
    struct FrameRecord
    {
        uint64_t                  frame = 0;
        uint64_t                  recomputeCount = 0;
        std::vector<SliceBinding> bindings;
        uint32_t                  unobservableTailSlices = 0;
        std::vector<CopyRange>    copies;
    };

    // A ring outgrown by the cursor arena, destroyed once its copies retired.
    struct RetiredRing
    {
        RenderGraph::RGReadbackRing<uint64_t> ring;
        uint32_t framesLeft = 0;
    };

    size_t RowsRegionBytes() const { return static_cast<size_t>(GPUDrawStreamBuilder::kStatsSliceCapacity) * m_RowBytes; }
    // Moves the oldest record into the spare list, keeping its storage.
    void RecycleOldestRecord();
    // Copies one completed slot's ranges into the CPU copies.
    void ApplyCopies(const void* slot, const std::vector<CopyRange>& copies);
    // Reduces one frame's bindings over the CPU copies into the reading.
    void Reduce(const FrameRecord& record);

    IDevice* m_Device = nullptr;
    // Payload = the frame's BeginArenaFrame count. A slot holds the stats rows at
    // [0, kStatsSliceCapacity * m_RowBytes) and the cursors after them.
    RenderGraph::RGReadbackRing<uint64_t> m_Ring;
    std::vector<RetiredRing> m_RetiredRings;
    uint32_t m_RowBytes = 0;

    // This frame, filled while scheduling.
    BufferHandle              m_FrameSlot{};
    bool                      m_FrameSlotOpened = false;
    std::vector<SliceBinding> m_FrameBindings;
    std::vector<CopyRange>    m_FrameCopies;
    uint32_t                  m_FrameUnobservableTailSlices = 0;

    // Records keep their vectors' storage when they are consumed, so steady frames allocate nothing.
    std::vector<FrameRecord> m_Records;
    std::vector<FrameRecord> m_SpareRecords;
    FrameRecord              m_NewestCompleted;

    // CPU copies of the stats rows and cursors. An elided call copies nothing, so its rows keep the
    // copy of the last frame that ran it, which the elision gate guarantees is still this layout,
    // as long as no record of that frame was lost (cursor growth, a dropped slot).
    std::vector<uint8_t>  m_RowsCopy;
    std::vector<uint32_t> m_CursorsCopy;

    std::vector<SliceStat>        m_Reading;
    uint64_t                      m_ReadingFrame = 0;
    uint64_t                      m_ReadingRecomputeCount = 0;
    bool                          m_HasReading = false;
    uint32_t                      m_ReadingUnobservableTailSlices = 0;
    Tripwire                      m_ReadingTripwire{};
    std::vector<TripwireSliceHit> m_ReadingTripwireSlices;
};

// Writes each slice's cursor-block base, relative to the call's claim, into `offsets` and returns the claim
// total. A slice takes one half for its head, one for a tail, and two for its caster-class blocks.
inline uint32_t FillSliceCursorOffsets(std::span<const uint32_t> tailIndex, std::span<const uint32_t> classIndex,
                                       uint32_t halfStride, std::vector<uint32_t>& offsets)
{
    assert(classIndex.size() == tailIndex.size());
    offsets.assign(tailIndex.size(), 0u);
    uint32_t end = 0u;
    for (size_t s = 0; s < tailIndex.size(); ++s)
    {
        offsets[s] = end;
        const uint32_t halves = 1u + (tailIndex[s] != GPUDrawStreamBuilder::kNoTailBlock ? 1u : 0u)
                                + (classIndex[s] != GPUDrawStreamBuilder::kNoCasterClassBlock ? 2u : 0u);
        end += halves * halfStride;
    }
    return end;
}

} // namespace Rendering
} // namespace GameEngine
