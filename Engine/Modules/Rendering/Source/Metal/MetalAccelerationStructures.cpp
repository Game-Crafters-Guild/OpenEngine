#include "MetalAccelerationStructures.h"

#include "Logger/Logger.h"
#include "MetalCommandList.h"
#include "MetalDevice.h"
#include "Types/GeometricReserve.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <string>
#include <type_traits>

namespace GameEngine
{
namespace Rendering
{

namespace
{

// Deferred-destruction margin in CollectGarbage ticks (one per scheduled
// frame), matching the Vulkan backend: an object is only reachable by frames
// recorded before its DeferDestroy, all retired after this many ticks.
constexpr uint64_t kDestroyMarginFrames = IDevice::kMaxSupportedFramesInFlight + 1;

// Metal requires acceleration-structure build scratch offsets to be 32-byte
// aligned. 256 is used here for the same reason the Vulkan backend aligns
// generously: it keeps every region comfortably inside the requirement on any
// family without querying a per-device property Metal does not expose.
constexpr uint64_t kScratchAlignment = 256;

constexpr uint64_t kMinScratchBytes = 1ull << 20;

// Vulkan packs customIndex/mask and sbtOffset/flags into the low 24 / high 8
// bits of two words (VkAccelerationStructureInstanceKHR bitfields). The engine
// writes that layout on every backend, so Metal decodes it here.
constexpr uint32_t kInstanceIndexMask = 0x00FFFFFFu;
constexpr uint32_t kInstanceFlagShift = 24u;
constexpr size_t kNonBlasInstanceBytes = offsetof(TlasInstanceData, BlasAddress);
static_assert(kNonBlasInstanceBytes == 56u,
              "TlasInstanceData non-BLAS fields must stay contiguous before BlasAddress");

MTL::Buffer* ResolveBuffer(MetalDevice& device, BufferHandle handle)
{
    MetalBuffer* buffer = handle.IsValid() ? device.GetMetalBuffer(handle) : nullptr;
    return buffer != nullptr ? buffer->buffer : nullptr;
}

MTL::IndexType ToMtlIndexType(IndexType type)
{
    return type == IndexType::Uint32 ? MTL::IndexTypeUInt32 : MTL::IndexTypeUInt16;
}

uint32_t IndexSizeBytes(IndexType type)
{
    return type == IndexType::Uint32 ? 4u : 2u;
}

MTL::AccelerationStructureUsage ToMtlUsage(BlasBuildFlags flags)
{
    NS::UInteger usage = MTL::AccelerationStructureUsageNone;
    if (HasBlasBuildFlag(flags, BlasBuildFlags::AllowUpdate))
    {
        usage |= MTL::AccelerationStructureUsageRefit;
    }
    if (HasBlasBuildFlag(flags, BlasBuildFlags::PreferFastBuild))
    {
        usage |= MTL::AccelerationStructureUsagePreferFastBuild;
    }
    return static_cast<MTL::AccelerationStructureUsage>(usage);
}

// Vulkan's VkGeometryInstanceFlagBitsKHR subset the engine emits -> Metal's
// instance options. Only facing-cull-disable is in use today (occlusion rays);
// unknown bits are dropped rather than reinterpreted.
MTL::AccelerationStructureInstanceOptions ToMtlInstanceOptions(uint32_t vkFlags)
{
    uint32_t options = MTL::AccelerationStructureInstanceOptionNone;
    if ((vkFlags & kTlasInstanceFlagTriangleFacingCullDisable) != 0u)
    {
        options |= MTL::AccelerationStructureInstanceOptionDisableTriangleCulling;
    }
    return static_cast<MTL::AccelerationStructureInstanceOptions>(options);
}

// The engine's TlasInstanceData carries a ROW-major 3x4 (element (row, col) at
// row * 4 + col). Metal wants a column-major packed_float4x3 (column j holds
// rows 0..2). Same twelve floats, different order — a memcpy would silently
// shear every instance, so the transpose is explicit.
void WriteTransposedTransform(const float (&rowMajor3x4)[12], MTL::PackedFloat4x3& out)
{
    for (int column = 0; column < 4; ++column)
    {
        out.columns[column].x = rowMajor3x4[0 * 4 + column];
        out.columns[column].y = rowMajor3x4[1 * 4 + column];
        out.columns[column].z = rowMajor3x4[2 * 4 + column];
    }
}

}  // namespace

MetalAccelerationStructures::MetalAccelerationStructures(MetalDevice& device)
    : m_Device(device)
{
    static_assert(std::is_nothrow_move_constructible_v<BlasSlot>,
                  "BlasSlot must be nothrow move-constructible for GenerationalVector growth");
    static_assert(std::is_nothrow_move_constructible_v<TlasSlot>,
                  "TlasSlot must be nothrow move-constructible for GenerationalVector growth");
}

MetalAccelerationStructures::~MetalAccelerationStructures()
{
    // Device teardown waits for idle before destroying backends, so immediate
    // release is safe here (mirrors other device-owned Metal objects).
    for (PendingDestroy& pending : m_PendingDestroy)
    {
        if (pending.As != nullptr)
        {
            pending.As->release();
        }
        if (pending.Storage.IsValid())
        {
            m_Device.DestroyBuffer(pending.Storage);
        }
    }
    m_Blas.ForEach([](::GenerationalVector::Handle, BlasSlot& slot) {
        if (slot.CompactedAs != nullptr)
        {
            slot.CompactedAs->release();
            slot.CompactedAs = nullptr;
        }
        if (slot.As != nullptr)
        {
            slot.As->release();
            slot.As = nullptr;
        }
    });
    m_TlasSlots.ForEach([this](::GenerationalVector::Handle, TlasSlot& slot) {
        if (slot.As != nullptr)
        {
            slot.As->release();
            slot.As = nullptr;
        }
        for (TlasSlot::InstanceStagingEntry& entry : slot.InstanceStagingRing)
        {
            if (entry.Buffer.IsValid())
            {
                m_Device.DestroyBuffer(entry.Buffer);
                entry.Buffer = BufferHandle{};
            }
        }
    });
    if (m_CompactionSizeBuffer.IsValid())
    {
        m_Device.DestroyBuffer(m_CompactionSizeBuffer);
    }
    if (m_Scratch.IsValid())
    {
        m_Device.DestroyBuffer(m_Scratch);
    }
}

MTL::PrimitiveAccelerationStructureDescriptor*
MetalAccelerationStructures::MakeBlasDescriptor(const BlasTriangleGeometry& geometry,
                                                BlasBuildFlags flags) const
{
    // Metal's geometry descriptor binds MTLBuffer objects, not device
    // addresses. The engine hands out pool addresses, so resolve them back to
    // the owning buffer (+ byte offset) through the device's registry.
    uint64_t vertexOffset = 0;
    MTL::Buffer* vertexBuffer = m_Device.FindBufferByGpuAddress(geometry.VertexAddress, vertexOffset);
    uint64_t indexOffset = 0;
    MTL::Buffer* indexBuffer = m_Device.FindBufferByGpuAddress(geometry.IndexAddress, indexOffset);
    if (vertexBuffer == nullptr || indexBuffer == nullptr)
    {
        Logger::Log::Error("MetalAccelerationStructures: BLAS geometry address did not resolve to a "
                           "live buffer (vertex {}, index {})",
                           geometry.VertexAddress, geometry.IndexAddress);
        return nullptr;
    }

    MTL::AccelerationStructureTriangleGeometryDescriptor* tris =
        MTL::AccelerationStructureTriangleGeometryDescriptor::descriptor();
    tris->setVertexBuffer(vertexBuffer);
    // Metal has no per-build "value added to every fetched index" (Vulkan's
    // firstVertex / vkCmdDrawIndexed vertexOffset). Folding it into the vertex
    // base is exactly equivalent: the fetch is base + index * stride either way.
    tris->setVertexBufferOffset(vertexOffset
                                + static_cast<uint64_t>(geometry.FirstVertex) * geometry.VertexStrideBytes);
    // Position leads every interleaved core vertex (VertexAttributeFlags
    // binding-0 contract), so the pool is read in place at full stride.
    tris->setVertexFormat(MTL::AttributeFormatFloat3);
    tris->setVertexStride(geometry.VertexStrideBytes);
    tris->setIndexBuffer(indexBuffer);
    tris->setIndexBufferOffset(indexOffset
                               + static_cast<uint64_t>(geometry.FirstIndex)
                                     * IndexSizeBytes(geometry.IndexKind));
    tris->setIndexType(ToMtlIndexType(geometry.IndexKind));
    tris->setTriangleCount(geometry.IndexCount / 3u);
    // Opaque-only, matching the Vulkan lane: today's casters are vertex-only
    // with no alpha test, so no intersection function is needed.
    tris->setOpaque(true);

    const MTL::AccelerationStructureGeometryDescriptor* geometries[] = {tris};
    NS::Array* geometryArray = NS::Array::array(reinterpret_cast<const NS::Object* const*>(geometries), 1);

    MTL::PrimitiveAccelerationStructureDescriptor* descriptor =
        MTL::PrimitiveAccelerationStructureDescriptor::descriptor();
    descriptor->setGeometryDescriptors(geometryArray);
    descriptor->setUsage(ToMtlUsage(flags));
    return descriptor;
}

bool MetalAccelerationStructures::EnsureScratchCapacity(uint64_t bytes)
{
    if (bytes <= m_ScratchCapacity)
    {
        return true;
    }

    if (m_Scratch.IsValid())
    {
        // Retire through OUR frame clock rather than DestroyBuffer: previous
        // frames' builds may still be writing this scratch.
        DeferDestroy(nullptr, m_Scratch);
    }

    uint64_t newCapacity = std::max<uint64_t>(m_ScratchCapacity * 2u, kMinScratchBytes);
    newCapacity          = std::max(newCapacity, bytes);

    BufferDesc desc{};
    desc.size        = newCapacity;
    desc.usage       = static_cast<uint32_t>(BufferUsage::Storage);
    desc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    desc.debugName   = "SceneAS.Scratch";
    BufferHandle handle = m_Device.CreateBuffer(desc);
    if (!handle.IsValid())
    {
        Logger::Log::Error("MetalAccelerationStructures: scratch alloc failed ({} bytes)", newCapacity);
        return false;
    }
    m_Scratch         = handle;
    m_ScratchCapacity = newCapacity;
    return true;
}

AccelerationStructureHandle MetalAccelerationStructures::CreateBlas(const BlasDesc& desc)
{
    if (desc.Geometry.IndexCount < 3u)
    {
        return {};
    }

    MTL::PrimitiveAccelerationStructureDescriptor* descriptor =
        MakeBlasDescriptor(desc.Geometry, desc.Flags);
    if (descriptor == nullptr)
    {
        return {};
    }

    const MTL::AccelerationStructureSizes sizes = m_Device.GetMTLDevice()->accelerationStructureSizes(descriptor);
    MTL::AccelerationStructure* as = m_Device.GetMTLDevice()->newAccelerationStructure(sizes.accelerationStructureSize);
    if (as == nullptr)
    {
        Logger::Log::Error("MetalAccelerationStructures: BLAS alloc failed ({} bytes)",
                           static_cast<uint64_t>(sizes.accelerationStructureSize));
        return {};
    }
    const char* label =
        (desc.DebugName != nullptr && desc.DebugName[0] != '\0') ? desc.DebugName : "SceneAS.BLAS";
    as->setLabel(NS::String::string(label, NS::UTF8StringEncoding));

    BlasSlot slot{};
    slot.As            = as;
    slot.StorageBytes  = sizes.accelerationStructureSize;
    slot.BuildSize     = sizes.buildScratchBufferSize;
    slot.RefitSize     = sizes.refitScratchBufferSize;
    slot.ReservedFrame = kNoReservedFrame;
    slot.Flags         = desc.Flags;
    slot.ReservedMode  = BlasBuildMode::Build;
    const ::GenerationalVector::Handle rawHandle = m_Blas.Create(std::move(slot));
    m_TotalBlasBytes += sizes.accelerationStructureSize;
    ++m_BlasMutationEpoch;

    return ToStrongHandle<AccelerationStructureTag>(rawHandle);
}

bool MetalAccelerationStructures::ReserveBlasScratch(AccelerationStructureHandle blas,
                                                     BlasBuildMode mode)
{
    BlasSlot* slot = m_Blas.Get(ToGenerationalHandle<::GenerationalVector::Handle>(blas));
    if (slot == nullptr)
    {
        return false;
    }
    if (mode == BlasBuildMode::Build && slot->IsCompacted)
    {
        assert(false
               && "MetalAccelerationStructures::ReserveBlasScratch: cannot run "
                  "BlasBuildMode::Build into a compacted BLAS; create a new BLAS or use "
                  "BlasBuildMode::Refit on an AllowUpdate BLAS");
        return false;
    }
    if (mode == BlasBuildMode::Refit && !HasBlasBuildFlag(slot->Flags, BlasBuildFlags::AllowUpdate))
    {
        assert(false
               && "MetalAccelerationStructures::ReserveBlasScratch: Refit requires "
                  "BlasBuildFlags::AllowUpdate in BlasDesc::Flags");
        return false;
    }
    if (mode == BlasBuildMode::Refit && !slot->HasRecordedBuild.Load(std::memory_order_acquire))
    {
        assert(false
               && "MetalAccelerationStructures::ReserveBlasScratch: Refit requires an initial "
                  "Build recorded first; reserve and record BlasBuildMode::Build before Refit");
        return false;
    }
    if (slot->ReservedFrame == m_FrameClock)
    {
        assert(false
               && "MetalAccelerationStructures::ReserveBlasScratch: BLAS already reserved this "
                  "frame; call ReserveBlasScratch at most once per BLAS between CollectGarbage ticks");
        return false;
    }

    const uint64_t scratchBytes =
        (mode == BlasBuildMode::Refit) ? slot->RefitSize : slot->BuildSize;
    if (scratchBytes > 0u)
    {
        const uint64_t alignedCursor = (m_ScratchCursor + kScratchAlignment - 1) & ~(kScratchAlignment - 1);
        if (!EnsureScratchCapacity(alignedCursor + scratchBytes))
        {
            return false;
        }
        slot->ScratchOffset = alignedCursor;
        m_ScratchCursor     = alignedCursor + scratchBytes;
    }
    else
    {
        slot->ScratchOffset = 0u;
    }
    slot->ReservedFrame = m_FrameClock;
    slot->ReservedMode  = mode;
    return true;
}

void MetalAccelerationStructures::RecordPreBuildBarrier(CommandList& /*cmd*/)
{
    // Metal has no equivalent command. The hazards this call exists to close on
    // Vulkan — build-after-build on the same structures, and scratch reuse at
    // recurring offsets — are covered by Metal's automatic hazard tracking:
    // every AS, and the scratch buffer, is a tracked resource, and all AS work
    // is recorded into one command buffer on one queue. Opening the
    // acceleration-structure encoder ends whatever encoder preceded it, which
    // is the ordering point. MetalCommandList::Barrier takes the same position
    // for the engine's general barriers.
}

void MetalAccelerationStructures::RecordBlasBuild(CommandList& cmd,
                                                  AccelerationStructureHandle blas,
                                                  const BlasTriangleGeometry& geometry)
{
    BlasSlot* slot = m_Blas.Get(ToGenerationalHandle<::GenerationalVector::Handle>(blas));
    if (slot == nullptr || slot->As == nullptr)
    {
        return;
    }
    if (slot->ReservedFrame != m_FrameClock)
    {
        assert(false
               && "MetalAccelerationStructures::RecordBlasBuild: BLAS not reserved in the current "
                  "frame; call ReserveBlasScratch before RecordBlasBuild");
        return;
    }

    const uint64_t requiredScratch =
        (slot->ReservedMode == BlasBuildMode::Refit) ? slot->RefitSize : slot->BuildSize;
    MTL::Buffer* scratch = nullptr;
    uint64_t scratchOffset = 0u;
    if (requiredScratch > 0u)
    {
        scratch = ResolveBuffer(m_Device, m_Scratch);
        if (scratch == nullptr)
        {
            return;
        }
        scratchOffset = slot->ScratchOffset;
    }

    MTL::PrimitiveAccelerationStructureDescriptor* descriptor =
        MakeBlasDescriptor(geometry, slot->Flags);
    if (descriptor == nullptr)
    {
        return;
    }

    MTL::AccelerationStructureCommandEncoder* encoder =
        static_cast<MetalCommandList&>(cmd).EnsureAccelerationStructureEncoder();
    if (encoder == nullptr)
    {
        return;
    }
    if (slot->ReservedMode == BlasBuildMode::Refit)
    {
        encoder->refitAccelerationStructure(slot->As, descriptor, slot->As, scratch, scratchOffset);
    }
    else
    {
        encoder->buildAccelerationStructure(slot->As, descriptor, scratch, scratchOffset);
        slot->HasRecordedBuild.Store(true, std::memory_order_release);
    }
}

bool MetalAccelerationStructures::EnsureCompactionSizeBuffer()
{
    if (m_CompactionSizeBuffer.IsValid() && m_CompactionSizeMapped != nullptr)
    {
        return true;
    }
    BufferDesc desc{};
    desc.size        = static_cast<uint64_t>(kCompactionSizePoolSlots) * sizeof(uint64_t);
    desc.usage       = static_cast<uint32_t>(BufferUsage::Storage);
    desc.memoryUsage = BufferMemoryUsage::Readback;
    desc.flags       = BufferCreateFlags::PersistentlyMapped;
    desc.debugName   = "SceneAS.CompactionSizes";
    m_CompactionSizeBuffer = m_Device.CreateBuffer(desc);
    m_CompactionSizeMapped = m_CompactionSizeBuffer.IsValid()
                                 ? static_cast<uint64_t*>(m_Device.MapBuffer(m_CompactionSizeBuffer))
                                 : nullptr;
    if (m_CompactionSizeMapped == nullptr)
    {
        if (m_CompactionSizeBuffer.IsValid())
        {
            m_Device.DestroyBuffer(m_CompactionSizeBuffer);
            m_CompactionSizeBuffer = {};
        }
        Logger::Log::Error("MetalAccelerationStructures: compaction size buffer alloc failed");
        return false;
    }
    std::memset(m_CompactionSizeMapped, 0, desc.size);
    m_FreeCompactionSlots.clear();
    m_FreeCompactionSlots.reserve(kCompactionSizePoolSlots);
    for (uint32_t slotIndex = kCompactionSizePoolSlots; slotIndex-- > 0u;)
    {
        m_FreeCompactionSlots.push_back(slotIndex);
    }
    return true;
}

void MetalAccelerationStructures::OnCompactionSubmitted(uint64_t batchId, IDevice::GpuSyncToken token)
{
    if (batchId == 0u || !token.IsValid())
    {
        return;
    }
    std::lock_guard<std::mutex> lock(m_SubmittedBatchesMutex);
    m_SubmittedBatches.push_back(SubmittedCompactionBatch{batchId, token});
    m_HasSubmittedBatches.store(true, std::memory_order_release);
}

void MetalAccelerationStructures::LatchSubmittedCompactionTokens()
{
    if (!m_HasSubmittedBatches.load(std::memory_order_acquire))
    {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_SubmittedBatchesMutex);
        if (m_SubmittedBatches.empty())
        {
            m_HasSubmittedBatches.store(false, std::memory_order_release);
            return;
        }
        m_SubmittedBatchesScratch.swap(m_SubmittedBatches);
        m_HasSubmittedBatches.store(false, std::memory_order_release);
    }

    for (const SubmittedCompactionBatch& submitted : m_SubmittedBatchesScratch)
    {
        std::erase_if(m_PendingSizeQueries,
                      [this, submitted](PendingSizeQuery& entry)
                      {
                          if (!entry.Recorded.Load(std::memory_order_acquire)
                              || entry.RecordBatch != submitted.BatchId)
                          {
                              return false;
                          }
                          if (BlasSlot* slot = m_Blas.Get(entry.SourceHandle))
                          {
                              if (slot->Compaction == CompactionPhase::QueryPending
                                  && slot->CompactionQuerySlot == entry.SlotIndex)
                              {
                                  slot->CompactionTargetToken = submitted.Token;
                              }
                          }
                          return true;
                      });
        std::erase_if(m_PendingCopies,
                      [this, submitted](PendingCompactionCopy& entry)
                      {
                          if (!entry.Recorded.Load(std::memory_order_acquire)
                              || entry.RecordBatch != submitted.BatchId)
                          {
                              return false;
                          }
                          if (BlasSlot* slot = m_Blas.Get(entry.SourceHandle))
                          {
                              if (slot->Compaction == CompactionPhase::CopyPending
                                  && slot->CompactedAs == entry.DstAs)
                              {
                                  slot->CompactionTargetToken = submitted.Token;
                              }
                          }
                          return true;
                      });
        for (RetiredCompactionSlot& retired : m_RetiredCompactionSlots)
        {
            if (!retired.TargetToken.IsValid() && retired.RecordBatch == submitted.BatchId)
            {
                retired.TargetToken = submitted.Token;
            }
        }
    }
    m_SubmittedBatchesScratch.clear();
}

void MetalAccelerationStructures::ReclaimRetiredCompactionSlots()
{
    std::erase_if(m_RetiredCompactionSlots,
                  [this](const RetiredCompactionSlot& retired)
                  {
                      if (!retired.TargetToken.IsValid())
                      {
                          return false;
                      }
                      if (m_Device.QueryGpuSyncToken(retired.TargetToken) != IDevice::GpuSyncStatus::Complete)
                      {
                          return false;
                      }
                      m_FreeCompactionSlots.push_back(retired.SlotIndex);
                      return true;
                  });
}

void MetalAccelerationStructures::CancelSlotCompaction(::GenerationalVector::Handle rawHandle, BlasSlot& slot)
{
    if (slot.Compaction == CompactionPhase::QueryPending)
    {
        bool foundPending    = false;
        bool wasRecorded     = false;
        uint64_t recordBatch = 0u;
        std::erase_if(m_PendingSizeQueries,
                      [rawHandle, &foundPending, &wasRecorded, &recordBatch](const PendingSizeQuery& entry)
                      {
                          if (entry.SourceHandle != rawHandle)
                          {
                              return false;
                          }
                          foundPending = true;
                          wasRecorded  = entry.Recorded.Load(std::memory_order_acquire);
                          recordBatch  = entry.RecordBatch;
                          return true;
                      });
        if (slot.CompactionQuerySlot != kInvalidCompactionSlot)
        {
            if (foundPending && !wasRecorded)
            {
                m_FreeCompactionSlots.push_back(slot.CompactionQuerySlot);
            }
            else
            {
                m_RetiredCompactionSlots.push_back(
                    RetiredCompactionSlot{slot.CompactionQuerySlot, recordBatch, slot.CompactionTargetToken});
            }
        }
        slot.CompactionQuerySlot   = kInvalidCompactionSlot;
        slot.CompactionTargetToken = {};
        slot.Compaction            = CompactionPhase::Done;
        return;
    }
    if (slot.Compaction == CompactionPhase::CopyPending)
    {
        std::erase_if(m_PendingCopies,
                      [rawHandle](const PendingCompactionCopy& entry) { return entry.SourceHandle == rawHandle; });
        if (slot.CompactedAs != nullptr)
        {
            DeferDestroy(slot.CompactedAs, BufferHandle{});
            slot.CompactedAs = nullptr;
        }
        slot.CompactedBytes        = 0u;
        slot.CompactionTargetToken = {};
        slot.Compaction            = CompactionPhase::Done;
    }
}

BlasCompactionResult MetalAccelerationStructures::TryCompactBlas(AccelerationStructureHandle blas)
{
    LatchSubmittedCompactionTokens();
    ReclaimRetiredCompactionSlots();

    const ::GenerationalVector::Handle rawHandle = ToGenerationalHandle<::GenerationalVector::Handle>(blas);
    BlasSlot* slot                               = m_Blas.Get(rawHandle);
    if (slot == nullptr || slot->As == nullptr || slot->IsCompacted
        || !HasBlasBuildFlag(slot->Flags, BlasBuildFlags::AllowCompaction)
        || !slot->HasRecordedBuild.Load(std::memory_order_acquire)
        || slot->Compaction == CompactionPhase::Done)
    {
        return {};
    }

    if (slot->Compaction == CompactionPhase::None)
    {
        if (!EnsureCompactionSizeBuffer())
        {
            slot->Compaction = CompactionPhase::Done;
            return {};
        }
        if (m_FreeCompactionSlots.empty())
        {
            return BlasCompactionResult{BlasCompactionStatus::Pending, {}};
        }
        const uint32_t querySlot = m_FreeCompactionSlots.back();
        m_FreeCompactionSlots.pop_back();
        m_CompactionSizeMapped[querySlot] = 0u;
        slot->Compaction                  = CompactionPhase::QueryPending;
        slot->CompactionQuerySlot         = querySlot;
        slot->CompactionTargetToken       = {};
        m_PendingSizeQueries.push_back(PendingSizeQuery{rawHandle, slot->As, querySlot, {}, 0u});
        return BlasCompactionResult{BlasCompactionStatus::Pending, {}};
    }

    if (slot->Compaction == CompactionPhase::QueryPending)
    {
        if (!slot->CompactionTargetToken.IsValid()
            || m_Device.QueryGpuSyncToken(slot->CompactionTargetToken) != IDevice::GpuSyncStatus::Complete)
        {
            return BlasCompactionResult{BlasCompactionStatus::Pending, {}};
        }
        const uint64_t compactedSize = m_CompactionSizeMapped[slot->CompactionQuerySlot];
        m_FreeCompactionSlots.push_back(slot->CompactionQuerySlot);
        slot->CompactionQuerySlot   = kInvalidCompactionSlot;
        slot->CompactionTargetToken = {};

        if (compactedSize == 0u || compactedSize >= slot->StorageBytes)
        {
            slot->Compaction = CompactionPhase::Done;
            return {};
        }

        MTL::AccelerationStructure* dstAs = m_Device.GetMTLDevice()->newAccelerationStructure(compactedSize);
        if (dstAs == nullptr)
        {
            Logger::Log::Error("MetalAccelerationStructures: compacted BLAS alloc failed ({} bytes)", compactedSize);
            slot->Compaction = CompactionPhase::Done;
            return {};
        }
        {
            const NS::SharedPtr<NS::AutoreleasePool> autoreleasePool =
                NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
            const char* sourceLabel =
                (slot->As->label() != nullptr) ? slot->As->label()->utf8String() : "SceneAS.BLAS";
            const std::string compactedLabel = std::string(sourceLabel) + ".Compacted";
            dstAs->setLabel(NS::String::string(compactedLabel.c_str(), NS::UTF8StringEncoding));
        }
        slot->CompactedAs    = dstAs;
        slot->CompactedBytes = compactedSize;
        slot->Compaction     = CompactionPhase::CopyPending;
        m_PendingCopies.push_back(PendingCompactionCopy{rawHandle, slot->As, dstAs, {}, 0u});
        return BlasCompactionResult{BlasCompactionStatus::Pending, {}};
    }

    if (slot->Compaction == CompactionPhase::CopyPending)
    {
        if (!slot->CompactionTargetToken.IsValid()
            || m_Device.QueryGpuSyncToken(slot->CompactionTargetToken) != IDevice::GpuSyncStatus::Complete)
        {
            return BlasCompactionResult{BlasCompactionStatus::Pending, {}};
        }
        BlasSlot compactedSlot{};
        compactedSlot.As            = slot->CompactedAs;
        compactedSlot.StorageBytes  = slot->CompactedBytes;
        compactedSlot.BuildSize     = slot->BuildSize;
        compactedSlot.RefitSize     = slot->RefitSize;
        compactedSlot.ReservedFrame = kNoReservedFrame;
        compactedSlot.Flags         = slot->Flags;
        compactedSlot.ReservedMode  = BlasBuildMode::Build;
        compactedSlot.HasRecordedBuild.Store(true, std::memory_order_release);
        compactedSlot.IsCompacted   = true;
        compactedSlot.Compaction    = CompactionPhase::Done;

        const uint64_t compactedBytes = slot->CompactedBytes;
        slot->CompactedAs             = nullptr;
        slot->CompactedBytes          = 0u;
        slot->CompactionTargetToken   = {};
        slot->Compaction              = CompactionPhase::Done;

        const ::GenerationalVector::Handle dstHandle = m_Blas.Create(std::move(compactedSlot));
        m_TotalBlasBytes += compactedBytes;
        ++m_BlasMutationEpoch;
        return BlasCompactionResult{
            BlasCompactionStatus::Ready,
            ToStrongHandle<AccelerationStructureTag>(dstHandle),
        };
    }

    return {};
}

bool MetalAccelerationStructures::HasPendingCompactionWork() const
{
    for (const PendingSizeQuery& query : m_PendingSizeQueries)
    {
        if (!query.Recorded.Load(std::memory_order_acquire))
        {
            return true;
        }
    }
    for (const PendingCompactionCopy& copy : m_PendingCopies)
    {
        if (!copy.Recorded.Load(std::memory_order_acquire))
        {
            return true;
        }
    }
    return false;
}

void MetalAccelerationStructures::RecordBlasCompactionWork(CommandList& cmd)
{
    if (!HasPendingCompactionWork())
    {
        return;
    }
    auto& metalCmd = static_cast<MetalCommandList&>(cmd);
    MTL::AccelerationStructureCommandEncoder* encoder = metalCmd.EnsureAccelerationStructureEncoder();
    if (encoder == nullptr)
    {
        return;
    }

    uint64_t batchId = metalCmd.GetCompactionRecordBatch();
    if (batchId == 0u)
    {
        batchId = m_NextCompactionBatch.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }
    bool recordedAny        = false;
    MTL::Buffer* sizeBuffer = ResolveBuffer(m_Device, m_CompactionSizeBuffer);
    for (PendingSizeQuery& query : m_PendingSizeQueries)
    {
        if (query.Recorded.Load(std::memory_order_acquire))
        {
            continue;
        }
        if (sizeBuffer == nullptr || query.SrcAs == nullptr)
        {
            continue;
        }
        encoder->writeCompactedAccelerationStructureSize(
            query.SrcAs, sizeBuffer, static_cast<NS::UInteger>(query.SlotIndex) * sizeof(uint64_t),
            MTL::DataTypeULong);
        query.RecordBatch = batchId;
        query.Recorded.Store(true, std::memory_order_release);
        recordedAny = true;
    }
    for (PendingCompactionCopy& copy : m_PendingCopies)
    {
        if (copy.Recorded.Load(std::memory_order_acquire))
        {
            continue;
        }
        if (copy.SrcAs == nullptr || copy.DstAs == nullptr)
        {
            continue;
        }
        encoder->copyAndCompactAccelerationStructure(copy.SrcAs, copy.DstAs);
        copy.RecordBatch = batchId;
        copy.Recorded.Store(true, std::memory_order_release);
        recordedAny = true;
    }
    if (recordedAny)
    {
        metalCmd.SetCompactionRecordBatch(batchId);
    }
}

uint64_t MetalAccelerationStructures::GetBlasDeviceAddress(AccelerationStructureHandle blas) const
{
    const ::GenerationalVector::Handle rawHandle = ToGenerationalHandle<::GenerationalVector::Handle>(blas);
    // GenerationalVector starts generations at 1 in the upper 32 bits, so every live value is non-zero.
    return m_Blas.IsValid(rawHandle) ? rawHandle.Value() : 0u;
}

void MetalAccelerationStructures::DeferDestroy(MTL::AccelerationStructure* as, BufferHandle storage)
{
    m_PendingDestroy.push_back(PendingDestroy{as, storage, m_FrameClock});
}

void MetalAccelerationStructures::DestroyBlas(AccelerationStructureHandle blas)
{
    LatchSubmittedCompactionTokens();
    ReclaimRetiredCompactionSlots();
    const ::GenerationalVector::Handle rawHandle = ToGenerationalHandle<::GenerationalVector::Handle>(blas);
    BlasSlot* slot = m_Blas.Get(rawHandle);
    if (slot == nullptr)
    {
        return;
    }
    CancelSlotCompaction(rawHandle, *slot);
    DeferDestroy(slot->As, BufferHandle{});
    m_TotalBlasBytes -= slot->StorageBytes;
    m_Blas.Destroy(rawHandle);
    ++m_BlasMutationEpoch;
}

uint64_t MetalAccelerationStructures::ReleaseAllStructures()
{
    LatchSubmittedCompactionTokens();
    ReclaimRetiredCompactionSlots();
    uint64_t releasedBytes = 0;

    m_Blas.ForEach([this, &releasedBytes](::GenerationalVector::Handle rawHandle, BlasSlot& slot) {
        releasedBytes += slot.CompactedBytes;
        CancelSlotCompaction(rawHandle, slot);
        DeferDestroy(slot.As, BufferHandle{});
        releasedBytes += slot.StorageBytes;
    });
    m_PendingSizeQueries.clear();
    m_PendingCopies.clear();
    m_Blas.Clear();
    m_TotalBlasBytes = 0;
    ++m_BlasMutationEpoch;

    // Legal only while no consumer holds a TLAS slot (see the interface doc),
    // so no slot content is left to release.
    assert(m_TlasSlots.Empty()
           && "ReleaseAllStructures: a consumer still holds a TLAS slot");

    if (m_CompactionSizeBuffer.IsValid())
    {
        DeferDestroy(nullptr, m_CompactionSizeBuffer);
        m_CompactionSizeBuffer = {};
        m_CompactionSizeMapped = nullptr;
        m_FreeCompactionSlots.clear();
        m_RetiredCompactionSlots.clear();
    }

    if (m_Scratch.IsValid())
    {
        DeferDestroy(nullptr, m_Scratch);
        releasedBytes += m_ScratchCapacity;
        m_Scratch         = {};
        m_ScratchCapacity = 0;
        m_ScratchCursor   = 0;
    }

    return releasedBytes;
}

MetalAccelerationStructures::TlasSlot* MetalAccelerationStructures::FindTlasSlot(TlasSlotHandle slot)
{
    return m_TlasSlots.Get(ToGenerationalHandle<::GenerationalVector::Handle>(slot));
}

const MetalAccelerationStructures::TlasSlot* MetalAccelerationStructures::FindTlasSlot(
    TlasSlotHandle slot) const
{
    return m_TlasSlots.Get(ToGenerationalHandle<::GenerationalVector::Handle>(slot));
}

TlasSlotHandle MetalAccelerationStructures::AcquireTlasSlot(const char* /*debugName*/)
{
    return ToStrongHandle<TlasSlotTag>(m_TlasSlots.Create());
}

void MetalAccelerationStructures::ReleaseTlasSlot(TlasSlotHandle slotHandle)
{
    const ::GenerationalVector::Handle rawHandle = ToGenerationalHandle<::GenerationalVector::Handle>(slotHandle);
    TlasSlot* slot = m_TlasSlots.Get(rawHandle);
    if (slot == nullptr)
    {
        return;
    }
    if (slot->As != nullptr)
    {
        DeferDestroy(slot->As, BufferHandle{});
    }
    for (TlasSlot::InstanceStagingEntry& entry : slot->InstanceStagingRing)
    {
        if (entry.Buffer.IsValid())
        {
            DeferDestroy(nullptr, entry.Buffer);
        }
    }
    m_TlasSlots.Destroy(rawHandle);
}

bool MetalAccelerationStructures::PrepareTlasStagingAndScratch(TlasSlot& target, uint32_t targetCapacity)
{
    const uint32_t nextIndex = (target.ActiveStagingIndex + 1u) % TlasSlot::kInstanceStagingRingDepth;
    TlasSlot::InstanceStagingEntry& entry = target.InstanceStagingRing[nextIndex];
    const uint64_t stagingBytes =
        static_cast<uint64_t>(targetCapacity) * sizeof(MTL::AccelerationStructureUserIDInstanceDescriptor);
    if (stagingBytes > entry.Bytes || !entry.Buffer.IsValid())
    {
        if (entry.Buffer.IsValid())
        {
            DeferDestroy(nullptr, entry.Buffer);
            entry.Buffer        = BufferHandle{};
            entry.Bytes         = 0;
            entry.CachedVersion = 0;
        }
        BufferDesc desc{};
        desc.size        = stagingBytes;
        desc.usage       = static_cast<uint32_t>(BufferUsage::Storage);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        desc.debugName   = "SceneAS.TLAS.Instances";
        entry.Buffer     = m_Device.CreateBuffer(desc);
        if (!entry.Buffer.IsValid())
        {
            return false;
        }
        entry.Bytes         = stagingBytes;
        entry.CachedVersion = 0;
    }
    const uint64_t alignedCursor = (m_ScratchCursor + kScratchAlignment - 1) & ~(kScratchAlignment - 1);
    if (!EnsureScratchCapacity(alignedCursor + target.ScratchBytes))
    {
        return false;
    }
    target.ActiveStagingIndex = nextIndex;
    target.ScratchOffset      = alignedCursor;
    m_ScratchCursor           = alignedCursor + target.ScratchBytes;
    return true;
}

bool MetalAccelerationStructures::PrepareTlas(TlasSlotHandle slotHandle, uint32_t instanceCount)
{
    TlasSlot* slot = FindTlasSlot(slotHandle);
    if (slot == nullptr)
    {
        return false;
    }
    // Size for at least one instance so an empty scene still yields a valid
    // (empty) TLAS for consumers to bind.
    const uint32_t sizedCount = std::max(instanceCount, 1u);

    if (sizedCount <= slot->Capacity && slot->As != nullptr)
    {
        return PrepareTlasStagingAndScratch(*slot, slot->Capacity);
    }

    // Metal sizes an instance TLAS from a descriptor carrying the instance
    // count; the instanced-structure array is only needed at build time.
    MTL::InstanceAccelerationStructureDescriptor* descriptor =
        MTL::InstanceAccelerationStructureDescriptor::descriptor();
    descriptor->setInstanceCount(sizedCount);
    descriptor->setInstanceDescriptorType(MTL::AccelerationStructureInstanceDescriptorTypeUserID);
    descriptor->setInstanceDescriptorStride(sizeof(MTL::AccelerationStructureUserIDInstanceDescriptor));
    descriptor->setUsage(MTL::AccelerationStructureUsageNone);

    const MTL::AccelerationStructureSizes sizes = m_Device.GetMTLDevice()->accelerationStructureSizes(descriptor);

    if (slot->As != nullptr)
    {
        DeferDestroy(slot->As, BufferHandle{});
        slot->As           = nullptr;
        slot->ResourceId   = 0;
        slot->StorageBytes = 0;
        slot->Capacity     = 0;
        // The replacement holds no built content until its RecordTlasBuild runs.
        slot->BuiltOnce = false;
    }

    MTL::AccelerationStructure* as =
        m_Device.GetMTLDevice()->newAccelerationStructure(sizes.accelerationStructureSize);
    if (as == nullptr)
    {
        Logger::Log::Error("MetalAccelerationStructures: TLAS alloc failed ({} bytes)",
                           static_cast<uint64_t>(sizes.accelerationStructureSize));
        return false;
    }
    as->setLabel(NS::String::string("SceneAS.TLAS", NS::UTF8StringEncoding));
    slot->As           = as;
    slot->ResourceId   = as->gpuResourceID()._impl;
    slot->StorageBytes = sizes.accelerationStructureSize;
    slot->ScratchBytes = sizes.buildScratchBufferSize;
    slot->Capacity     = sizedCount;

    return PrepareTlasStagingAndScratch(*slot, slot->Capacity);
}

void MetalAccelerationStructures::TranslateTlasInstances(
    TlasSlot& slot,
    const TlasInstanceData* source,
    uint32_t writtenCount,
    MTL::AccelerationStructureUserIDInstanceDescriptor* destination)
{
    TlasSlot::InstanceStagingEntry& stagingEntry = slot.InstanceStagingRing[slot.ActiveStagingIndex];
    const size_t sourceBytes = static_cast<size_t>(writtenCount) * sizeof(TlasInstanceData);
    const size_t translatedBytes =
        static_cast<size_t>(writtenCount) * sizeof(MTL::AccelerationStructureUserIDInstanceDescriptor);

    const bool fullCacheHit =
        slot.HasCachedTranslation
        && slot.CachedBlasMutationEpoch == m_BlasMutationEpoch
        && writtenCount == slot.CachedInstanceCount
        && (writtenCount == 0u || std::memcmp(source, slot.CachedInstances.data(), sourceBytes) == 0);
    if (fullCacheHit)
    {
        if (writtenCount > 0u && stagingEntry.CachedVersion != slot.TranslationVersion)
        {
            std::memcpy(destination, slot.CachedTranslated.data(), translatedBytes);
        }
        stagingEntry.CachedVersion       = slot.TranslationVersion;
        slot.LastTranslatedInstanceCount = 0u;
        return;
    }

    if (slot.BlasRemapStamp.size() < m_Blas.Capacity())
    {
        slot.BlasRemapStamp.resize(m_Blas.Capacity(), 0u);
        slot.BlasRemapIndex.resize(m_Blas.Capacity(), 0u);
    }
    if (++slot.RemapEpoch == 0u)
    {
        std::fill(slot.BlasRemapStamp.begin(), slot.BlasRemapStamp.end(), 0u);
        slot.RemapEpoch = 1u;
    }
    const uint32_t remapEpoch = slot.RemapEpoch;

    slot.ReferencedMtlObjects.clear();
    slot.ReferencedBlas.clear();
    const size_t maxDistinctBlas = std::min<size_t>(writtenCount, m_Blas.Size());
    GameEngine::ReserveGeometric(slot.ReferencedMtlObjects, maxDistinctBlas);
    GameEngine::ReserveGeometric(slot.ReferencedBlas, maxDistinctBlas);

    const uint32_t previousCachedCount = slot.HasCachedTranslation ? slot.CachedInstanceCount : 0u;
    if (slot.CachedInstances.size() < writtenCount)
    {
        GameEngine::ReserveGeometric(slot.CachedInstances, writtenCount);
        slot.CachedInstances.resize(writtenCount);
    }
    if (slot.CachedTranslated.size() < writtenCount)
    {
        GameEngine::ReserveGeometric(slot.CachedTranslated, writtenCount);
        slot.CachedTranslated.resize(writtenCount);
    }

    uint32_t translatedCount = 0u;
    for (uint32_t instanceIndex = 0u; instanceIndex < writtenCount; ++instanceIndex)
    {
        const TlasInstanceData& input = source[instanceIndex];
        MTL::AccelerationStructureUserIDInstanceDescriptor& output = slot.CachedTranslated[instanceIndex];

        const bool nonBlasUnchanged =
            instanceIndex < previousCachedCount
            && std::memcmp(&input, &slot.CachedInstances[instanceIndex], kNonBlasInstanceBytes) == 0;
        if (!nonBlasUnchanged)
        {
            WriteTransposedTransform(input.Transform, output.transformationMatrix);
            // rayQueryGetIntersectionInstanceCustomIndexEXT maps to MSL get_committed_user_instance_id().
            output.userID = input.CustomIndexAndMask & kInstanceIndexMask;
            output.intersectionFunctionTableOffset = input.SbtOffsetAndFlags & kInstanceIndexMask;
            output.options = ToMtlInstanceOptions(input.SbtOffsetAndFlags >> kInstanceFlagShift);
            ++translatedCount;
        }

        uint32_t arrayIndex = 0u;
        bool hasValidBlas   = false;
        if (input.BlasAddress != 0u)
        {
            const ::GenerationalVector::Handle blasHandle(input.BlasAddress);
            const BlasSlot* blasSlot = m_Blas.Get(blasHandle);
            if (blasSlot != nullptr && blasSlot->As != nullptr)
            {
                const uint32_t poolIndex = blasHandle.Index();
                assert(poolIndex < slot.BlasRemapStamp.size());
                if (slot.BlasRemapStamp[poolIndex] == remapEpoch)
                {
                    arrayIndex = slot.BlasRemapIndex[poolIndex];
                }
                else
                {
                    arrayIndex = static_cast<uint32_t>(slot.ReferencedMtlObjects.size());
                    slot.ReferencedMtlObjects.push_back(blasSlot->As);
                    slot.ReferencedBlas.push_back(blasHandle);
                    slot.BlasRemapStamp[poolIndex] = remapEpoch;
                    slot.BlasRemapIndex[poolIndex] = arrayIndex;
                }
                hasValidBlas = true;
            }
        }

        output.accelerationStructureIndex = arrayIndex;
        // Zero mask marks instances with missing or stale BLAS handles inactive in Metal.
        output.mask = hasValidBlas ? (input.CustomIndexAndMask >> kInstanceFlagShift) : 0u;
        if (!nonBlasUnchanged || slot.CachedInstances[instanceIndex].BlasAddress != input.BlasAddress)
        {
            slot.CachedInstances[instanceIndex] = input;
        }
    }

    slot.CachedInstanceCount         = writtenCount;
    slot.LastTranslatedInstanceCount = translatedCount;
    slot.CachedBlasMutationEpoch     = m_BlasMutationEpoch;
    slot.HasCachedTranslation        = true;
    if (++slot.TranslationVersion == 0u)
    {
        slot.TranslationVersion = 1u;
        for (TlasSlot::InstanceStagingEntry& entry : slot.InstanceStagingRing)
        {
            entry.CachedVersion = 0u;
        }
    }
    if (writtenCount > 0u)
    {
        std::memcpy(destination, slot.CachedTranslated.data(), translatedBytes);
    }
    stagingEntry.CachedVersion = slot.TranslationVersion;
}

void MetalAccelerationStructures::RecordTlasBuild(CommandList& cmd,
                                                  TlasSlotHandle slotHandle,
                                                  BufferHandle instanceBuffer,
                                                  uint64_t instanceBufferOffset,
                                                  uint32_t instanceCount)
{
    TlasSlot* slot = FindTlasSlot(slotHandle);
    if (slot == nullptr || slot->As == nullptr)
    {
        return;
    }
    const TlasSlot::InstanceStagingEntry& stagingEntry = slot->InstanceStagingRing[slot->ActiveStagingIndex];
    const BufferHandle stagingBuffer = stagingEntry.Buffer;
    if (!stagingBuffer.IsValid())
    {
        return;
    }
    MTL::Buffer* scratch = ResolveBuffer(m_Device, m_Scratch);
    if (scratch == nullptr)
    {
        return;
    }

    // Translate the engine's Vulkan-shaped instance records into Metal's.
    // Both are host-visible (the source is a mapped Upload buffer), so this is
    // a CPU pass over `instanceCount` 64-byte records. It writes only THIS
    // slot's staging buffer and each slot's RecordTlasBuild runs once per
    // frame, so parallel pass recording across slots stays safe — but unlike
    // the Vulkan backend this call is not purely command recording.
    const auto* source = static_cast<const TlasInstanceData*>(m_Device.MapBuffer(instanceBuffer));
    auto* destination =
        static_cast<MTL::AccelerationStructureUserIDInstanceDescriptor*>(m_Device.MapBuffer(stagingBuffer));
    if (source == nullptr || destination == nullptr)
    {
        return;
    }
    source = reinterpret_cast<const TlasInstanceData*>(reinterpret_cast<const uint8_t*>(source)
                                                      + instanceBufferOffset);

    const uint32_t stagingCapacity =
        static_cast<uint32_t>(stagingEntry.Bytes / sizeof(MTL::AccelerationStructureUserIDInstanceDescriptor));
    const uint32_t writtenCount = std::min({instanceCount, slot->Capacity, stagingCapacity});
    TranslateTlasInstances(*slot, source, writtenCount, destination);

    const uint32_t activeInstanceCount = slot->ReferencedMtlObjects.empty() ? 0u : writtenCount;
    MTL::InstanceAccelerationStructureDescriptor* descriptor =
        MTL::InstanceAccelerationStructureDescriptor::descriptor();
    descriptor->setInstanceCount(activeInstanceCount);
    descriptor->setInstanceDescriptorType(MTL::AccelerationStructureInstanceDescriptorTypeUserID);
    descriptor->setInstanceDescriptorStride(sizeof(MTL::AccelerationStructureUserIDInstanceDescriptor));
    descriptor->setInstanceDescriptorBuffer(ResolveBuffer(m_Device, stagingBuffer));
    descriptor->setInstanceDescriptorBufferOffset(0);
    descriptor->setUsage(MTL::AccelerationStructureUsageNone);
    if (!slot->ReferencedMtlObjects.empty())
    {
        descriptor->setInstancedAccelerationStructures(
            NS::Array::array(slot->ReferencedMtlObjects.data(), slot->ReferencedMtlObjects.size()));
    }

    MTL::AccelerationStructureCommandEncoder* encoder =
        static_cast<MetalCommandList&>(cmd).EnsureAccelerationStructureEncoder();
    if (encoder == nullptr)
    {
        return;
    }
    encoder->buildAccelerationStructure(slot->As, descriptor, scratch, slot->ScratchOffset);
    slot->BuiltOnce = true;
}

bool MetalAccelerationStructures::IsTlasBuilt(TlasSlotHandle slotHandle) const
{
    const TlasSlot* slot = FindTlasSlot(slotHandle);
    return slot != nullptr && slot->BuiltOnce;
}

uint64_t MetalAccelerationStructures::GetTlasDeviceAddress(TlasSlotHandle slotHandle) const
{
    const TlasSlot* slot = FindTlasSlot(slotHandle);
    return slot != nullptr ? slot->ResourceId : 0;
}

BufferHandle MetalAccelerationStructures::GetActiveInstanceStagingBuffer(TlasSlotHandle slotHandle) const
{
    const TlasSlot* slot = FindTlasSlot(slotHandle);
    return slot != nullptr ? slot->InstanceStagingRing[slot->ActiveStagingIndex].Buffer : BufferHandle{};
}

uint32_t MetalAccelerationStructures::DebugGetLastTlasTranslatedInstanceCount(TlasSlotHandle slotHandle) const
{
    const TlasSlot* slot = FindTlasSlot(slotHandle);
    return slot != nullptr ? slot->LastTranslatedInstanceCount : 0u;
}

uint64_t MetalAccelerationStructures::DebugGetBlasRefitScratchBytes(AccelerationStructureHandle blas) const
{
    const BlasSlot* slot = m_Blas.Get(ToGenerationalHandle<::GenerationalVector::Handle>(blas));
    return slot != nullptr ? slot->RefitSize : 0u;
}

void MetalAccelerationStructures::CollectTlasResidentResources(TlasSlotHandle slotHandle,
                                                               std::vector<MTL::Resource*>& out) const
{
    const TlasSlot* slot = FindTlasSlot(slotHandle);
    if (slot == nullptr || slot->As == nullptr)
    {
        return;
    }
    out.push_back(slot->As);
    for (const ::GenerationalVector::Handle blasHandle : slot->ReferencedBlas)
    {
        const BlasSlot* blasSlot = m_Blas.Get(blasHandle);
        if (blasSlot != nullptr && blasSlot->As != nullptr)
        {
            out.push_back(blasSlot->As);
        }
    }
}

uint64_t MetalAccelerationStructures::GetTotalTlasMemoryBytes() const
{
    uint64_t totalBytes = 0;
    m_TlasSlots.ForEach([&totalBytes](::GenerationalVector::Handle, const TlasSlot& slot)
                        {
                            if (slot.As != nullptr)
                                totalBytes += slot.StorageBytes;
                        });
    return totalBytes;
}

void MetalAccelerationStructures::CollectGarbage()
{
    LatchSubmittedCompactionTokens();
    ReclaimRetiredCompactionSlots();
    ++m_FrameClock;
    m_ScratchCursor = 0;  // regions are per-frame; ordering comes from Metal's
                          // hazard tracking on the single queue

    std::erase_if(m_PendingDestroy,
                  [this](PendingDestroy& pending)
                  {
                      if (m_FrameClock - pending.FrameStamp <= kDestroyMarginFrames)
                      {
                          return false;
                      }
                      if (pending.As != nullptr)
                      {
                          pending.As->release();
                      }
                      if (pending.Storage.IsValid())
                      {
                          m_Device.DestroyBuffer(pending.Storage);
                      }
                      return true;
                  });
}

}  // namespace Rendering
}  // namespace GameEngine
