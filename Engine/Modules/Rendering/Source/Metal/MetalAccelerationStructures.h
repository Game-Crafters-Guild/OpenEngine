#pragma once

#include "../Core/MovableAtomicBool.h"
#include "GenerationalVector/GenerationalVector.hpp"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/Device.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include <Metal/Metal.hpp>

namespace GameEngine
{
namespace Rendering
{

class MetalDevice;

// Metal implementation of the minimal AS backend. Owned by MetalDevice;
// constructed only when the GPU family supports MTLAccelerationStructure and
// MSL intersection_query.
//
// Two places where Metal's model genuinely differs from Vulkan's, both
// visible in this class's contract:
//
// 1. A BLAS is a first-class MTLAccelerationStructure object, not a view over
//    an engine buffer, so BLAS storage never goes through CreateBuffer. Only
//    the shared build scratch is an engine buffer.
//
// 2. Metal has no acceleration-structure device address. A TLAS instance
//    record references its BLAS by INDEX into the TLAS descriptor's
//    instancedAccelerationStructures array, and a shader references a TLAS by
//    MTLResourceID. GetBlasDeviceAddress / GetTlasDeviceAddress therefore
//    return generational-handle and resource-id values respectively — see their
//    declarations below. The names come from the shared interface; on this
//    backend they are not addresses and must never be arithmetic'd like one.
//
// Scratch strategy mirrors the Vulkan backend (one grow-only device-local
// buffer per frame batch, disjoint regions handed out by ReserveBlasScratch,
// cursor reset in CollectGarbage). That is not Vulkan-shaped thinking leaking
// across: the IAccelerationStructureBackend contract is written around a
// reserve-then-record scratch batch, and Metal's build takes the same
// (buffer, offset) pair, so the same strategy is also the idiomatic Metal one.
class MetalAccelerationStructures final : public IAccelerationStructureBackend
{
  public:
    explicit MetalAccelerationStructures(MetalDevice& device);
    ~MetalAccelerationStructures() override;
    MetalAccelerationStructures(const MetalAccelerationStructures&)            = delete;
    MetalAccelerationStructures& operator=(const MetalAccelerationStructures&) = delete;

    AccelerationStructureHandle CreateBlas(const BlasDesc& desc) override;
    bool ReserveBlasScratch(AccelerationStructureHandle blas, BlasBuildMode mode) override;
    void RecordPreBuildBarrier(CommandList& cmd) override;
    void RecordBlasBuild(CommandList& cmd,
                         AccelerationStructureHandle blas,
                         const BlasTriangleGeometry& geometry) override;
    BlasCompactionResult TryCompactBlas(AccelerationStructureHandle blas) override;
    bool HasPendingCompactionWork() const override;
    void RecordBlasCompactionWork(CommandList& cmd) override;
    // Records the exact graphics submission token for a submitted compaction batch.
    void OnCompactionSubmitted(uint64_t batchId, IDevice::GpuSyncToken token);

    // NOT an address: the opaque 64-bit generational handle value (0 when invalid).
    // RecordTlasBuild validates slot liveness and generation, then remaps it to
    // an index in the TLAS descriptor's instancedAccelerationStructures array.
    uint64_t GetBlasDeviceAddress(AccelerationStructureHandle blas) const override;

    void DestroyBlas(AccelerationStructureHandle blas) override;
    uint64_t ReleaseAllStructures() override;

    TlasSlotHandle AcquireTlasSlot(const char* debugName) override;
    void ReleaseTlasSlot(TlasSlotHandle slot) override;
    bool PrepareTlas(TlasSlotHandle slot, uint32_t instanceCount) override;
    void RecordTlasBuild(CommandList& cmd,
                         TlasSlotHandle slot,
                         BufferHandle instanceBuffer,
                         uint64_t instanceBufferOffset,
                         uint32_t instanceCount) override;
    bool IsTlasBuilt(TlasSlotHandle slot) const override;

    // NOT an address: the TLAS object's MTLResourceID, the value a shader uses
    // to reference the structure through an argument buffer. 0 until the slot
    // has been created by PrepareTlas.
    uint64_t GetTlasDeviceAddress(TlasSlotHandle slot) const override;

    // Appends the TLAS object and every BLAS its last build referenced.
    // Binding a TLAS through an argument buffer does NOT make the primitive
    // structures it instances resident — an intersection query against a
    // non-resident BLAS faults — so the descriptor write declares them all.
    // Reads state RecordTlasBuild wrote earlier in the frame; callers must be
    // ordered after that pass (they are: nothing traces a TLAS it has not
    // built).
    void CollectTlasResidentResources(TlasSlotHandle slot, std::vector<MTL::Resource*>& out) const;

    void CollectGarbage() override;

    uint64_t GetTotalBlasMemoryBytes() const override { return m_TotalBlasBytes; }
    uint32_t GetLiveBlasCount() const override { return static_cast<uint32_t>(m_Blas.Size()); }
    uint64_t GetTotalTlasMemoryBytes() const override;
    uint64_t GetBuildScratchMemoryBytes() const override { return m_ScratchCapacity; }

    // Diagnostic slot-pool capacities for tests verifying bounded slot recycling.
    uint32_t GetBlasSlotPoolSize() const { return static_cast<uint32_t>(m_Blas.Capacity()); }
    uint32_t GetTlasSlotPoolSize() const { return static_cast<uint32_t>(m_TlasSlots.Capacity()); }

    // Internal test seams: active staging buffer, translation count, scratch metrics.
    BufferHandle GetActiveInstanceStagingBuffer(TlasSlotHandle slot) const;
    uint32_t DebugGetLastTlasTranslatedInstanceCount(TlasSlotHandle slot) const;
    uint64_t DebugGetScratchCursorBytes() const { return m_ScratchCursor; }
    uint64_t DebugGetScratchCapacityBytes() const { return m_ScratchCapacity; }
    uint64_t DebugGetBlasRefitScratchBytes(AccelerationStructureHandle blas) const;

  private:
    static constexpr uint64_t kNoReservedFrame         = ~uint64_t{0};
    static constexpr uint32_t kInvalidCompactionSlot   = ~uint32_t{0};
    static constexpr uint32_t kCompactionSizePoolSlots = 256u;

    enum class CompactionPhase : uint8_t
    {
        None,
        QueryPending,
        CopyPending,
        Done,
    };

    struct BlasSlot
    {
        MTL::AccelerationStructure* As          = nullptr;  // owned (+1)
        uint64_t StorageBytes                   = 0;
        uint64_t ScratchOffset                  = 0;  // region assigned for this frame
        uint64_t BuildSize                      = 0;  // buildScratchBufferSize
        uint64_t RefitSize                      = 0;  // refitScratchBufferSize
        uint64_t ReservedFrame                  = kNoReservedFrame;
        BlasBuildFlags Flags                    = BlasBuildFlags::None;
        BlasBuildMode ReservedMode              = BlasBuildMode::Build;
        MovableAtomicBool HasRecordedBuild{};
        bool IsCompacted                        = false;
        CompactionPhase Compaction              = CompactionPhase::None;
        uint32_t CompactionQuerySlot            = kInvalidCompactionSlot;
        IDevice::GpuSyncToken CompactionTargetToken{};
        MTL::AccelerationStructure* CompactedAs = nullptr;  // owned (+1) until published
        uint64_t CompactedBytes                 = 0;
    };

    struct PendingSizeQuery
    {
        ::GenerationalVector::Handle SourceHandle{};
        MTL::AccelerationStructure* SrcAs = nullptr;
        uint32_t SlotIndex                = 0u;
        MovableAtomicBool Recorded{};
        uint64_t RecordBatch              = 0u;
    };

    struct PendingCompactionCopy
    {
        ::GenerationalVector::Handle SourceHandle{};
        MTL::AccelerationStructure* SrcAs = nullptr;
        MTL::AccelerationStructure* DstAs = nullptr;
        MovableAtomicBool Recorded{};
        uint64_t RecordBatch              = 0u;
    };

    struct RetiredCompactionSlot
    {
        uint32_t SlotIndex   = 0u;
        uint64_t RecordBatch = 0u;
        IDevice::GpuSyncToken TargetToken{};
    };

    struct SubmittedCompactionBatch
    {
        uint64_t BatchId = 0u;
        IDevice::GpuSyncToken Token{};
    };

    struct TlasSlot
    {
        MTL::AccelerationStructure* As = nullptr;  // owned (+1)
        uint64_t ResourceId            = 0;
        uint64_t StorageBytes          = 0;
        uint64_t ScratchBytes          = 0;
        uint64_t ScratchOffset         = 0;
        uint32_t Capacity              = 0;  // instances the object was sized for
        // Ring of translated Metal instance staging buffers rotated per PrepareTlas
        // so consecutive rebuilds never overwrite a prior in-flight GPU build's input.
        static constexpr uint32_t kInstanceStagingRingDepth = IDevice::kMaxFrameRingDepth + 1u;
        struct InstanceStagingEntry
        {
            BufferHandle Buffer{};
            uint64_t Bytes         = 0;
            uint64_t CachedVersion = 0;
        };
        std::array<InstanceStagingEntry, kInstanceStagingRingDepth> InstanceStagingRing{};
        uint32_t ActiveStagingIndex = kInstanceStagingRingDepth - 1u;
        // Per-slot translation scratch reused across RecordTlasBuild calls.
        std::vector<uint32_t> BlasRemapStamp;
        std::vector<uint32_t> BlasRemapIndex;
        uint32_t RemapEpoch = 0;
        std::vector<const NS::Object*> ReferencedMtlObjects;
        // Generational BLAS handles referenced by the last build, for residency.
        std::vector<::GenerationalVector::Handle> ReferencedBlas;
        // Cached source and translated descriptors for incremental instance updates.
        std::vector<TlasInstanceData> CachedInstances;
        std::vector<MTL::AccelerationStructureUserIDInstanceDescriptor> CachedTranslated;
        uint32_t CachedInstanceCount        = 0;
        uint32_t LastTranslatedInstanceCount = 0;
        uint64_t CachedBlasMutationEpoch    = 0;
        uint64_t TranslationVersion         = 0;
        bool HasCachedTranslation           = false;
        bool BuiltOnce                      = false;
    };

    struct PendingDestroy
    {
        MTL::AccelerationStructure* As = nullptr;
        BufferHandle Storage{};
        uint64_t FrameStamp = 0;
    };

    // Builds the triangle descriptor for `geometry` and `flags`, resolving pool
    // device addresses back to (MTLBuffer, offset) pairs. Returns an
    // autoreleased descriptor, or nullptr when an address does not resolve.
    MTL::PrimitiveAccelerationStructureDescriptor* MakeBlasDescriptor(
        const BlasTriangleGeometry& geometry,
        BlasBuildFlags flags) const;

    void TranslateTlasInstances(TlasSlot& slot,
                                const TlasInstanceData* source,
                                uint32_t writtenCount,
                                MTL::AccelerationStructureUserIDInstanceDescriptor* destination);
    bool PrepareTlasStagingAndScratch(TlasSlot& target, uint32_t targetCapacity);
    bool EnsureScratchCapacity(uint64_t bytes);
    bool EnsureCompactionSizeBuffer();
    void LatchSubmittedCompactionTokens();
    void ReclaimRetiredCompactionSlots();
    void CancelSlotCompaction(::GenerationalVector::Handle rawHandle, BlasSlot& slot);
    void DeferDestroy(MTL::AccelerationStructure* as, BufferHandle storage);
    TlasSlot* FindTlasSlot(TlasSlotHandle slot);
    const TlasSlot* FindTlasSlot(TlasSlotHandle slot) const;

    MetalDevice& m_Device;

    ::GenerationalVector::GenerationalVector<BlasSlot> m_Blas;
    uint64_t m_TotalBlasBytes    = 0;
    uint64_t m_BlasMutationEpoch = 0;

    BufferHandle m_Scratch{};
    uint64_t m_ScratchCapacity = 0;
    uint64_t m_ScratchCursor   = 0;

    BufferHandle m_CompactionSizeBuffer{};
    uint64_t* m_CompactionSizeMapped = nullptr;
    std::vector<uint32_t> m_FreeCompactionSlots;
    std::vector<RetiredCompactionSlot> m_RetiredCompactionSlots;
    std::vector<PendingSizeQuery> m_PendingSizeQueries;
    std::vector<PendingCompactionCopy> m_PendingCopies;
    std::atomic<uint64_t> m_NextCompactionBatch{0u};
    std::atomic<bool> m_HasSubmittedBatches{false};
    std::mutex m_SubmittedBatchesMutex;
    std::vector<SubmittedCompactionBatch> m_SubmittedBatches;
    std::vector<SubmittedCompactionBatch> m_SubmittedBatchesScratch;

    ::GenerationalVector::GenerationalVector<TlasSlot> m_TlasSlots;

    std::vector<PendingDestroy> m_PendingDestroy;
    uint64_t m_FrameClock = 0;
};

}  // namespace Rendering
}  // namespace GameEngine
