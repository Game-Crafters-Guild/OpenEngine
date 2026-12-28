/**
 * @file GPUScene.cpp
 * @brief Implementation of GPU Scene Management System
 */

#include "Rendering/Core/GPUScene.h"
#include "RowPathLimits.h"
#include "Logger/Logger.h"
#include "Rendering/Common/MatrixUtils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Types/GeometricReserve.h"
#include "Types/StringUtils.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/SpecializationConstants.h"

static_assert(GameEngine::Rendering::kMaxCullingViewsPerDispatch ==
                  GameEngine::Rendering::kMaxViewsPerCullingDispatch,
              "kMaxCullingViewsPerDispatch (GPUCulling.h) and "
              "kMaxViewsPerCullingDispatch (GPUScene.h) must stay in sync — "
              "both pin the shader's frustumPlanes[N][6] / sliceOffsets[N] sizes.");
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>

namespace GameEngine
{
namespace Rendering
{

namespace
{
// Optional, host-provided loader for the culling compute shader. When set,
// CreateCullingPipeline() will call this to retrieve SPIR-V bytes instead of
// performing any file I/O itself. This keeps renderer-core independent of
// the asset system and concrete paths.
GPUScene::CullingShaderLoaderFunc g_CullingShaderLoader = nullptr;
constexpr const char* kFrustumCullingPkg = "Shaders/frustum_culling.shaderpkg";
// The culling and the scatter dispatch (rows + 63) / 64 workgroups in the first dimension, one row per invocation.
constexpr uint64_t kRowsPerCullingWorkGroup = 64u;

// The words of the start log line for each term of the instance row limit.
const char* InstanceRowLimitTermName(InstanceRowLimitTerm term)
{
    switch (term)
    {
    case InstanceRowLimitTerm::Requested:
        return "the requested limit";
    case InstanceRowLimitTerm::EngineMaximum:
        return "the engine maximum";
    case InstanceRowLimitTerm::StorageBindingRange:
        return "the device storage-buffer binding range";
    case InstanceRowLimitTerm::DispatchWidth:
        return "the device compute dispatch width";
    case InstanceRowLimitTerm::IndirectDrawCount:
        return "the device indirect draw count";
    }
    return "an unknown term";
}

// Lowers `limit` to `rows` with `term` when `rows` is smaller. A tie keeps the earlier term.
void LowerRowLimit(InstanceRowLimit& limit, uint64_t rows, InstanceRowLimitTerm term)
{
    if (rows < limit.Rows)
        limit = {static_cast<uint32_t>(rows), term};
}

// Descriptor set layout used both for pipeline creation and per-dispatch
// descriptor sets in the GPU culling pass. Matches frustum_culling.comp:
//   set = 0, binding 0: GPUInstance buffer (SSBO)
//   set = 0, binding 1: GPUCullingData buffer (SSBO)
//   set = 0, binding 2: frustumResults / visibility buffer (SSBO)
//   set = 0, binding 3: per-material deformation margins (SSBO)
// The shader declares bindings 0, 1 and 3 `readonly`, so the layout marks them read-only too.
DescriptorSetLayoutDesc MakeCullingDescriptorSetLayout()
{
    DescriptorSetLayoutDesc layout;
    layout.debugName = "CullingDescriptorSetLayout";

    DescriptorBinding instanceBinding;
    instanceBinding.binding = 0;
    instanceBinding.type = DescriptorType::StorageBuffer;
    instanceBinding.count = 1;
    instanceBinding.shaderStages = kShaderStageCompute;
    instanceBinding.debugName = "InstanceDataBuffer";
    instanceBinding.flags = kDescriptorBindingReadOnlyStorage;
    layout.bindings.push_back(instanceBinding);

    DescriptorBinding cullingDataBinding;
    cullingDataBinding.binding = 1;
    cullingDataBinding.type = DescriptorType::StorageBuffer;
    cullingDataBinding.count = 1;
    cullingDataBinding.shaderStages = kShaderStageCompute;
    cullingDataBinding.debugName = "CullingDataBuffer";
    cullingDataBinding.flags = kDescriptorBindingReadOnlyStorage;
    layout.bindings.push_back(cullingDataBinding);

    DescriptorBinding visibilityBinding;
    visibilityBinding.binding = 2;
    visibilityBinding.type = DescriptorType::StorageBuffer;
    visibilityBinding.count = 1;
    visibilityBinding.shaderStages = kShaderStageCompute;
    visibilityBinding.debugName = "VisibilityResultsBuffer";
    layout.bindings.push_back(visibilityBinding);

    DescriptorBinding marginBinding;
    marginBinding.binding = 3;
    marginBinding.type = DescriptorType::StorageBuffer;
    marginBinding.count = 1;
    marginBinding.shaderStages = kShaderStageCompute;
    marginBinding.debugName = "DeformationMarginBuffer";
    marginBinding.flags = kDescriptorBindingReadOnlyStorage;
    layout.bindings.push_back(marginBinding);

    return layout;
}

// World-space box of a row's bounding sphere, with its center composed against sector (0,0,0).
// A row without bounds (radius <= 0, as a tombstone) gives AABB::Empty().
Mathematics::AABB InstanceWorldBox(const GPUInstance& instance)
{
    const float radius = instance.boundingRadius;
    if (radius <= 0.0f)
        return Mathematics::AABB::Empty();
    const Vector3 center =
        SectorLocalPointRelativeTo(instance.boundingCenter, instance.sectorPacked[0], instance.sectorPacked[1], {0, 0, 0});
    return {{center.x - radius, center.y - radius, center.z - radius},
            {center.x + radius, center.y + radius, center.z + radius}};
}

// True when two rows have the same bounding sphere and sector, so their world boxes are equal.
bool SameWorldBoxFields(const GPUInstance& a, const GPUInstance& b)
{
    return a.boundingCenter.x == b.boundingCenter.x && a.boundingCenter.y == b.boundingCenter.y &&
           a.boundingCenter.z == b.boundingCenter.z && a.boundingRadius == b.boundingRadius &&
           a.sectorPacked[0] == b.sectorPacked[0] && a.sectorPacked[1] == b.sectorPacked[1];
}

GPUInstance MakeTombstoneInstance()
{
    GPUInstance instance{};
    instance.meshIndex = GPUScene::kTombstoneMeshIndex;
    instance.materialIndex = 0xFFFFFFFFu;
    instance.boundingRadius = 0.0f;
    return instance;
}

// GE_SCATTER_COMPACT gates the coalesced scatter-hot mirror (Scatter.World
// fetch lever). Default on; "0" restores the pre-lever full-fat fetch path for
// A/B benching. Read once per process — GPUDrawStreamBuilder reads the same var
// to pick the matching pipeline/binding, so they agree by construction.
bool ScatterHotEnabledFromEnv()
{
    static const bool kEnabled = []()
    {
        const char* env = std::getenv("GE_SCATTER_COMPACT");
        return env == nullptr || env[0] != '0';
    }();
    return kEnabled;
}

struct CullingPushConstants
{
	    // Number of candidate instances processed by this pass. The first
	    // candidate index is provided via GPUCullingData::firstInstance so the
	    // compute shader can address arbitrary subranges of the global instance
	    // buffer.
	    uint32_t instanceCount;
	    uint32_t padding1;
	    uint32_t padding2;
	    uint32_t padding3;
	    // Per-view output base offset (in *element* units, i.e. uint32_t slots)
	    // into the shared visibility buffer. The shader writes to
	    //   frustumResults[sliceOffsets[c] + localIndex]
	    // The whole visibility buffer is bound at descriptor offset 0 so this
	    // is the sole control surface for per-view fan-out. The N=1 PSO
	    // variant reads only sliceOffsets[0].
	    uint32_t sliceOffsets[kMaxViewsPerCullingDispatch];
};
// 4-uint header + 4-uint sliceOffsets array. Must match the std430 push-constant
// block declared in frustum_culling.comp. Tripping this assert means the shader
// and host structs have drifted — fix BEFORE shipping or every culling
// dispatch silently reads garbage offsets.
static_assert(sizeof(CullingPushConstants) == 32,
              "CullingPushConstants must match frustum_culling.comp push-constant block layout");
} // anonymous namespace

void GPUScene::SetCullingShaderLoader(CullingShaderLoaderFunc loader)
{
    g_CullingShaderLoader = loader;
}

GPUScene::GPUScene(IDevice* device)
    : m_Device(device),
      m_DebugName("GPUScene"),
      m_MaxInstances(0),
      m_MaxMeshes(0),
      m_InstanceCount(0),
      m_MeshCount(0),
      m_InstancesDirty(false),
      m_MeshesDirty(false),
      m_FrameIndex(0),
      m_FrameSlot(0),
      m_FramesInFlight(device ? device->GetFramesInFlight() : 1u),
      m_ScatterHotEnabled(ScatterHotEnabledFromEnv()),
      m_CullingPipeline(INVALID_PIPELINE_HANDLE),
      m_CullingSetDesc{MakeCullingDescriptorSetLayout(), "GPUScene_Culling_DS0", true}
{
    assert(m_Device != nullptr);
}

GPUScene::~GPUScene()
{
    Shutdown();
}

InstanceRowLimit ComputeInstanceRowLimit(const RenderingDeviceCapabilities& capabilities, uint32_t requested)
{
    InstanceRowLimit limit{requested, InstanceRowLimitTerm::Requested};
    LowerRowLimit(limit, GPUScene::kMaxInstanceRows, InstanceRowLimitTerm::EngineMaximum);
    // One storage-buffer binding covers the whole instance table (the culling binds it at
    // capacity x sizeof(GPUInstance)), so the binding range bounds the rows. 0 states no range.
    if (capabilities.maxStorageBufferBindingSize != 0)
        LowerRowLimit(limit, uint64_t{capabilities.maxStorageBufferBindingSize} / sizeof(GPUInstance),
                      InstanceRowLimitTerm::StorageBindingRange);
    LowerRowLimit(limit, uint64_t{capabilities.maxComputeWorkGroupCountX} * kRowsPerCullingWorkGroup,
                  InstanceRowLimitTerm::DispatchWidth);
    LowerRowLimit(limit, capabilities.maxDrawIndirectCount, InstanceRowLimitTerm::IndirectDrawCount);
    return limit;
}

bool GPUScene::Initialize(uint32_t instanceRowLimit, uint32_t maxMeshes, bool cullsOnGpu)
{
    m_CullsOnGpu = cullsOnGpu;
    const InstanceRowLimit limit = ComputeInstanceRowLimit(m_Device->GetCapabilities(), instanceRowLimit);
    m_MaxInstances = limit.Rows;
    m_MaxMeshes = maxMeshes;
    m_MeshCapacityErrorLogged = false;
    m_InstanceRowLimitReported = false;
    m_InstanceGrowthFailureReported = false;
    m_InstanceRowRefusedFrame.reset();
    Logger::Log::Info("GPUScene: instance row limit {} (asked {}; set by {}), {} mesh rows", m_MaxInstances,
                      instanceRowLimit, InstanceRowLimitTermName(limit.Term), maxMeshes);

    // Each slot's first instance upload must be a full one.
    for (uint32_t s = 0; s < kMaxFramesInFlight; ++s)
    {
        m_InstanceDirtyAllSlots[s] = true;
        m_Frames[s].instanceCapacity = std::min(kInitialInstanceCapacity, m_MaxInstances);
    }

    // The CPU instance arrays start at the GPU buffers' first capacity; AddInstance doubles them.
    const uint32_t initialInstanceRows = std::min(kInitialInstanceCapacity, m_MaxInstances);
    m_Instances.reserve(initialInstanceRows);
    // m_Instances keeps its capacity across Shutdown: the free set, the world box blocks and the skinned row lists
    // cover that capacity.
    m_FreeInstanceSlots.Reserve(static_cast<uint32_t>(m_Instances.capacity()));
    m_WorldBounds.Reserve(m_Instances.capacity());
    m_SkinnedRows.reserve(m_Instances.capacity());
    m_SkinnedRowPlaces.reserve(m_Instances.capacity());
    if (m_ScatterHotEnabled)
        m_ScatterHot.reserve(initialInstanceRows);
    m_Meshes.reserve(maxMeshes);

    m_ChangedSlotLogStart = m_ChangedSlotLogCount;

    // Create GPU buffers
    CreateBuffers();

    // GPUScene owns only the GPU culling compute pipeline; HZB and per-view
    // visibility resources live under GPUCullingPipeline.
    RequestCullingPipeline();

    Logger::Log::Debug("GPUScene: initialized");
    return true;
}

namespace
{
// One buffer of a frame slot's row set (instance, scatter hot, far sphere): `rowBytes` per row for `rowCapacity` rows,
// at least `minimumBytes`; host-written, frame-slotted.
BufferHandle CreateSlotBuffer(IDevice& device, size_t minimumBytes, size_t rowBytes, uint32_t rowCapacity,
                              uint32_t usage, const char* debugName)
{
    BufferDesc d{};
    d.size = std::max(minimumBytes, static_cast<size_t>(rowCapacity) * rowBytes);
    d.usage = usage;
    d.memoryUsage = BufferMemoryUsage::Upload;
    // FrameSlotted: one element of a ring as deep as the device paces, so the CPU writes it
    // only behind BeginFrame, where UpdateGPUBuffers runs.
    d.flags = BufferCreateFlags::FrameSlotted;
    d.debugName = debugName;
    return device.CreateBuffer(d);
}

// Frees a frame slot's row set in the order instance, scatter hot, far sphere, and clears each handle. Only for
// buffers that no frame in flight reads: the device does not protect such a read on every backend.
void FreeSlotBuffers(IDevice& device, GPUSceneFrameResources& frame)
{
    for (BufferHandle* buffer : {&frame.instanceBuffer, &frame.scatterHotBuffer, &frame.farSphereBuffer})
    {
        if (buffer->IsValid())
            device.DestroyBuffer(*buffer);
        *buffer = {};
    }
}

// Retires a frame slot's row set and clears each handle. The passes that the frame declared before a growth still
// bind the old buffers.
void RetireSlotBuffers(RetiredBufferQueue& retired, GPUSceneFrameResources& frame)
{
    for (BufferHandle* buffer : {&frame.instanceBuffer, &frame.scatterHotBuffer, &frame.farSphereBuffer})
    {
        retired.Retire(*buffer);
        *buffer = {};
    }
}
} // namespace

void GPUScene::Shutdown()
{
    if (m_Device)
    {
        // Destroy buffers
        m_RetiredSlotBuffers.DestroyAll(*m_Device);
        for (uint32_t i = 0; i < kMaxFramesInFlight; ++i)
        {
            auto& fr = m_Frames[i];
            FreeSlotBuffers(*m_Device, fr);
            m_FarSphereBufferFailureReported[i] = false;
            if (fr.meshBuffer.IsValid())
                m_Device->DestroyBuffer(fr.meshBuffer);
            fr = {};
        }

        // Destroy pipelines
        if (m_CullingPipeline.IsValid())
        {
            m_Device->DestroyPipeline(m_CullingPipeline);
            m_CullingPipeline = INVALID_PIPELINE_HANDLE;
        }
    }

    // Clear CPU data
    m_Instances.clear();
    m_ScatterHot.clear();
    m_FarSpheres.clear();
    m_SkinnedRows.clear();
    m_SkinnedRowPlaces.clear();
    m_FreeInstanceSlots.Clear();
    m_Meshes.clear();
    m_BatchRegistry.Clear();
    m_FreeMeshSlots.clear();

    m_PrevVisibleResetSlots.clear();
    // Every slot is gone without a release entry: move the log's start past
    // every cursor handed out, so each consumer rebuilds what it keyed by slot.
    m_ReleaseLogStart = GetReleasedSlotCount() + 1u;
    m_ReleaseLog.clear();
    m_ChangedSlotLogEnabled = false;
    std::vector<uint32_t>{}.swap(m_ChangedSlotLog);
    m_ChangedSlotLogCount += 1u;
    m_ChangedSlotLogStart = m_ChangedSlotLogCount;
    m_InstanceContinuityStamps.clear();
    m_ContinuityResetSlots.clear();
    m_InstanceSlotHighWater = 0;

    m_InstanceCount = 0;
    m_MeshCount = 0;
    m_WorldBounds.Clear();
}

void GPUScene::ReprovisionAfterDeviceRebuild()
{
    if (!m_Device)
        return;

    // Recreate the GPU buffers over the dead handle members. CreateBuffers
    // assigns fresh handles unconditionally; the old VkBuffers were already freed
    // by the device-rebuild teardown, so there is nothing to destroy here (and
    // DestroyBuffer on a dead handle would double-free a recycled slot).
    // The retired buffers were freed by the same teardown.
    m_RetiredSlotBuffers.Forget();
    CreateBuffers();

    // The lazily-created culling pipeline handles are dead; drop them ALL so they
    // recompile on next use (the device's concrete pipeline cache was cleared too).
    // The single-view handle AND its "attempted" latch must reset together — a
    // reset handle whose latch stayed true never recreates (CreateCullingPipeline
    // early-returns), leaving culling pipeline-less. The cascade (N=2..4) variants
    // are worse: a stale-but-still-IsValid() handle is returned as-is by
    // GetOrCreateCascadeCullingPipeline, so its SetPipeline resolves null on the
    // rebuilt device, the bind is silently skipped, and the next SetConstants
    // pushes against whatever pipeline was last bound — tripping the push-constant
    // range assert on the first resumed frame.
    m_CullingPipeline = INVALID_PIPELINE_HANDLE;
    m_CullingPipelineId = {};
    m_CullingPipelineCreationAttempted = false;
    for (uint32_t v = 0; v <= kMaxViewsPerCullingDispatch; ++v)
    {
        m_CascadeCullingPipelines[v] = INVALID_PIPELINE_HANDLE;
        m_CascadeCullingPipelineAttempted[v] = false;
    }
    RequestCullingPipeline();

    // Force a full re-upload of the retained CPU mirror. UpdateGPUBuffers only
    // touches the current slot, so mark every slot fully dirty: the first frame
    // after resume uploads immediately and the rest converge as they rotate in.
    for (uint32_t s = 0; s < kMaxFramesInFlight; ++s)
    {
        m_InstanceDirtyAllSlots[s] = true;
        m_InstancesDirtySlots[s] = true;
        m_MeshesDirtySlots[s] = true;
    }

    // Upload the current slot now; remaining slots flush as they become current.
    UpdateGPUBuffers();
}

namespace
{
// Sets instance `instanceIndex`'s dirty bit in one slot's bit array and
// reports whether its word was clean before, which is when the word joins the
// slot's dirty-word list (exactly once: bits are only cleared at the flush).
// Atomic, because UpdateInstances' concurrent ranges can share a word.
bool SetInstanceDirtyBit(std::vector<uint64_t>& bits, uint32_t instanceIndex)
{
    const uint64_t bit = 1ull << (instanceIndex % 64u);
    return std::atomic_ref<uint64_t>(bits[instanceIndex / 64u]).fetch_or(bit, std::memory_order_relaxed) == 0ull;
}
} // namespace

void GPUScene::MarkInstanceDirtyAllSlots(uint32_t instanceIndex)
{
    const uint32_t word = instanceIndex / 64u;
    for (uint32_t s = 0; s < m_FramesInFlight; ++s)
    {
        if (m_InstanceDirtyAllSlots[s])
            continue;
        auto& bits = m_InstanceDirtyBits[s];
        if (word >= bits.size())
            bits.resize(word + 1u, 0ull);
        if (SetInstanceDirtyBit(bits, instanceIndex))
            m_InstanceDirtyWords[s].push_back(word);
    }
}

void GPUScene::NoteSkinnedRow(uint32_t row, bool wasSkinned, bool isSkinned)
{
    if (wasSkinned == isSkinned)
        return;
    uint32_t& place = m_SkinnedRowPlaces[row];
    if (isSkinned)
    {
        place = static_cast<uint32_t>(m_SkinnedRows.size());
        m_SkinnedRows.push_back(row);
        return;
    }
    assert(place < m_SkinnedRows.size() && m_SkinnedRows[place] == row && "GPUScene: the skinned row list lost a row");
    const uint32_t moved = m_SkinnedRows.back();
    m_SkinnedRows[place] = moved;
    m_SkinnedRowPlaces[moved] = place;
    m_SkinnedRows.pop_back();
    place = kNotSkinnedRow;
}

uint32_t GPUScene::AddInstance(const GPUInstance& instance)
{
    assert(!m_RowBatchInFlight.load(std::memory_order_relaxed) &&
           "GPUScene::AddInstance during UpdateInstances: no other mutator may run while its rows copy");
    // A refused row gets no slot, so no dispatch, upload or submission ever covers it.
    if (m_FreeInstanceSlots.GetSetCount() == 0u && m_Instances.size() >= m_MaxInstances)
    {
        m_InstanceRowRefusedFrame = m_FrameIndex;
        ReportInstanceRowLimit();
        return kInvalidInstanceIndex;
    }
    // Removal is also called by ECS resource-release hooks. Provision its
    // dirty-word storage before a new row becomes owned/live.
    const size_t rows = m_Instances.size() + (m_FreeInstanceSlots.GetSetCount() == 0u ? 1 : 0);
    // Doubling from the first capacity gives the GPU buffers' power-of-two capacities. The
    // appends below cannot throw, so the instance arrays and the free set stay size-locked.
    const size_t capacityBefore = m_Instances.capacity();
    ReserveGeometric(m_Instances, rows);
    if (m_Instances.capacity() != capacityBefore)
    {
        m_FreeInstanceSlots.Reserve(static_cast<uint32_t>(m_Instances.capacity()));
        m_WorldBounds.Reserve(m_Instances.capacity());
        m_SkinnedRows.reserve(m_Instances.capacity());
        m_SkinnedRowPlaces.reserve(m_Instances.capacity());
    }
    if (m_ScatterHotEnabled)
        ReserveGeometric(m_ScatterHot, rows);
    // The release log takes one entry per removed row: room for every live row
    // keeps RemoveInstances allocation-free (its trim only erases).
    ReserveGeometric(m_ReleaseLog, m_ReleaseLog.size() + m_InstanceCount + 1u);
    const size_t words = (rows + 63) / 64;
    for (uint32_t slot = 0; slot < m_FramesInFlight; ++slot)
    {
        ReserveGeometric(m_InstanceDirtyWords[slot], words);
        auto& bits = m_InstanceDirtyBits[slot];
        ReserveGeometric(bits, words);
        if (bits.size() < words)
            bits.resize(words, 0);
    }
    uint32_t index = AllocateInstanceSlot();

    if (index < m_Instances.size())
    {
        m_Instances[index] = instance;
    }
    else
    {
        m_Instances.push_back(instance);
        // The free set stays size-locked to m_Instances; a fresh slot is live.
        m_FreeInstanceSlots.PushBack();
    }

    // Mirror stays index-locked to m_Instances (same append/reuse decision).
    if (m_ScatterHotEnabled)
    {
        if (index < m_ScatterHot.size())
            m_ScatterHot[index] = MakeScatterHot(instance);
        else
            m_ScatterHot.push_back(MakeScatterHot(instance));
    }

    // Continuity stamp: sized to the high-water mark, never trimmed, so a
    // recycled slot AND a re-appended trimmed index both continue the prior
    // tenant's count and the two tenants can never share a stamp.
    AdvanceContinuityStamp(index);

    // Two-phase HZB history reset: a slot the scene has used before (free-slot
    // reuse or re-append into a trimmed index) may still hold the prior tenant's
    // prevVisible occlusion state, so queue it for a 0xFFFFFFFF reset. A slot at
    // the high-water mark is genuinely fresh — its prevVisible is the buffer's
    // 0xFFFFFFFF first-touch fill, so no reset is owed.
    if (index < m_InstanceSlotHighWater)
        m_PrevVisibleResetSlots.push_back(index);
    else
        m_InstanceSlotHighWater = index + 1u;

    // A reused slot holds a tombstone, which reads no skin palette.
    if (m_SkinnedRowPlaces.size() <= index)
        m_SkinnedRowPlaces.resize(static_cast<size_t>(index) + 1u, kNotSkinnedRow);
    NoteSkinnedRow(index, false, ReadsSkinPalette(instance));

    m_InstanceCount++;
    m_InstancesDirty = true;
    // A new row has no old box, so it can only widen its block's box.
    m_WorldBounds.NoteChange(index, Mathematics::AABB::Empty(), InstanceWorldBox(instance));
    ApplyWorldBounds();
    MarkInstanceDirtyAllSlots(index);
    if (m_ChangedSlotLogEnabled)
        RecordChangedInstanceSlot(index);
    for (uint32_t s = 0; s < m_FramesInFlight; ++s) m_InstancesDirtySlots[s] = true;

    // Reused free slots always hold a tombstone (RemoveInstance wrote it
    // before freeing), so Add never owes a decrement for the previous tenant.
    m_BatchRegistry.OnInstanceAdded(instance.materialIndex, instance.meshIndex,
                                    (instance.flags & kInstanceFlagMirrored) != 0u);

    assert(m_FreeInstanceSlots.GetSize() == m_Instances.size() &&
           "GPUScene: the free set and the rows are size-locked");
    return index;
}

void GPUScene::UpdateInstance(uint32_t instanceIndex, const GPUInstance& instance)
{
    assert(!m_RowBatchInFlight.load(std::memory_order_relaxed) &&
           "GPUScene::UpdateInstance during UpdateInstances: no other mutator may run while its rows copy");
    if (instanceIndex >= m_Instances.size())
    {
        Logger::Log::Warning("GPUScene: Invalid instance index {}", instanceIndex);
        return;
    }

    // Callers that rebuild instances every frame (asset previews, feature
    // renderers) usually produce identical bytes — don't dirty the row for
    // a no-op write. (Byte-identical rows imply identical batch keys, so the
    // registry never misses a membership change through this early-out.)
    if (std::memcmp(&m_Instances[instanceIndex], &instance, sizeof(GPUInstance)) == 0)
        return;

    m_BatchRegistry.OnInstanceUpdated(
        m_Instances[instanceIndex].materialIndex, m_Instances[instanceIndex].meshIndex,
        (m_Instances[instanceIndex].flags & kInstanceFlagMirrored) != 0u,
        instance.materialIndex, instance.meshIndex,
        (instance.flags & kInstanceFlagMirrored) != 0u);
    NoteRowBounds(instanceIndex, m_Instances[instanceIndex], instance);
    NoteSkinnedRow(instanceIndex, ReadsSkinPalette(m_Instances[instanceIndex]), ReadsSkinPalette(instance));
    m_Instances[instanceIndex] = instance;
    // The no-op skip above compared the whole 240 B; a change reaching here can
    // touch scatter-hot fields, so refresh the mirror row unconditionally (it
    // is a byte-cheap subset of what we just wrote).
    if (m_ScatterHotEnabled && instanceIndex < m_ScatterHot.size())
        m_ScatterHot[instanceIndex] = MakeScatterHot(instance);
    m_InstancesDirty = true;
    ApplyWorldBounds();
    MarkInstanceDirtyAllSlots(instanceIndex);
    if (m_ChangedSlotLogEnabled)
        RecordChangedInstanceSlot(instanceIndex);
    for (uint32_t s = 0; s < m_FramesInFlight; ++s) m_InstancesDirtySlots[s] = true;
}

void GPUScene::SetInstanceFarSphere(uint32_t instanceIndex, const GPUFarSphere& sphere)
{
    assert(!m_RowBatchInFlight.load(std::memory_order_relaxed) &&
           "GPUScene::SetInstanceFarSphere during UpdateInstances: no other mutator may run while its rows copy");
    if (instanceIndex >= m_Instances.size())
    {
        Logger::Log::Warning("GPUScene: Invalid instance index {} for a far sphere", instanceIndex);
        return;
    }
    if (m_FarSpheres.size() < m_Instances.size())
        m_FarSpheres.resize(m_Instances.size(), GPUFarSphere{});
    if (std::memcmp(&m_FarSpheres[instanceIndex], &sphere, sizeof(GPUFarSphere)) == 0)
        return;
    m_FarSpheres[instanceIndex] = sphere;
    MarkInstanceDirtyAllSlots(instanceIndex);
    for (uint32_t s = 0; s < m_FramesInFlight; ++s)
        m_InstancesDirtySlots[s] = true;
}

#ifndef NDEBUG
void GPUScene::AssertEachRowWrittenOnce(std::span<const InstanceWrite> writes)
{
    if (++m_RowBatchNumber == 0)
    {
        std::fill(m_RowBatchStamp.begin(), m_RowBatchStamp.end(), 0u);
        m_RowBatchNumber = 1;
    }
    if (m_RowBatchStamp.size() < m_Instances.size())
        m_RowBatchStamp.resize(m_Instances.size(), 0u);
    for (const InstanceWrite& write : writes)
    {
        if (write.InstanceIndex >= m_RowBatchStamp.size())
            continue; // the bookkeeping phase warns about an out-of-range index
        uint32_t& stamp = m_RowBatchStamp[write.InstanceIndex];
        assert(stamp != m_RowBatchNumber &&
               "GPUScene::UpdateInstances: an instance index appears twice in the span; "
               "write each row once (dedupe the writes, keeping the last)");
        stamp = m_RowBatchNumber;
    }
}
#endif

void GPUScene::UpdateInstances(std::span<const InstanceWrite> writes, RangeRunner runRanges)
{
    if (writes.empty())
        return;
    assert(!m_RowBatchInFlight.load(std::memory_order_relaxed) && "GPUScene::UpdateInstances re-entered");
#ifndef NDEBUG
    AssertEachRowWrittenOnce(writes);
#endif

    // The row phase marks dirty bits in place, so every slot's bit array must
    // already cover every row; AddInstance keeps it so, this restates it.
    const size_t words = (m_Instances.size() + 63u) / 64u;
    for (uint32_t s = 0; s < m_FramesInFlight; ++s)
        if (m_InstanceDirtyBits[s].size() < words)
            m_InstanceDirtyBits[s].resize(words, 0ull);

    // Row phase, concurrent over disjoint writes (see CopyInstanceRows): rows,
    // scatter-hot rows and dirty bits, with each range's outcome merged once.
    m_RowWriteOutcomes.resize(writes.size());
    m_RowBatchExceptions.clear();
    m_RowBatchAnyChanged = false;
    m_RowBatchInFlight.store(true, std::memory_order_relaxed);
    runRanges(writes.size(), [this, writes](size_t begin, size_t end) { CopyInstanceRows(writes, begin, end); });
    m_RowBatchInFlight.store(false, std::memory_order_relaxed);

    // The writes the row phase could not finish, in span order: an index past
    // the scene is reported, and a changed batch key or skin palette reading updates
    // the registry and the skinned rows in the order per-write UpdateInstance calls would. Usually none.
    std::sort(m_RowBatchExceptions.begin(), m_RowBatchExceptions.end());
    for (const size_t i : m_RowBatchExceptions)
    {
        const RowWriteOutcome& outcome = m_RowWriteOutcomes[i];
        if (outcome.InstanceIndex >= m_Instances.size())
        {
            Logger::Log::Warning("GPUScene: Invalid instance index {}", outcome.InstanceIndex);
            continue;
        }
        m_BatchRegistry.OnInstanceUpdated(outcome.OldMaterialIndex, outcome.OldMeshIndex,
                                          outcome.OldMirrored, outcome.NewMaterialIndex,
                                          outcome.NewMeshIndex, outcome.NewMirrored);
        NoteSkinnedRow(outcome.InstanceIndex, outcome.OldSkinned, outcome.NewSkinned);
    }
    if (!m_RowBatchAnyChanged)
        return;
    m_InstancesDirty = true;
    ApplyWorldBounds();
    for (uint32_t s = 0; s < m_FramesInFlight; ++s) m_InstancesDirtySlots[s] = true;
}

void GPUScene::CopyInstanceRows(std::span<const InstanceWrite> writes, size_t begin, size_t end)
{
    // Touches only the rows of writes [begin, end) (indices are unique across
    // the span) and their outcome slots, so disjoint ranges run concurrently.
    // Two ranges can share a dirty word: the bit is set with an atomic OR, and
    // the range whose OR turned the word nonzero lists it, so each word is
    // listed once per slot. The list's order is free (the flush sorts it).
    const size_t rowCount = m_Instances.size();
    const bool logChangedSlots = m_ChangedSlotLogEnabled;
    uint32_t newWords[kMaxFramesInFlight][kRowBatchWordStage];
    uint32_t newWordCount[kMaxFramesInFlight]{};
    uint32_t changedSlots[kRowBatchWordStage];
    uint32_t changedSlotCount = 0;
    std::vector<size_t> exceptions;
    bool anyChanged = false;
    InstanceBoundsBlocks::BlockChange boundsStage[kRowBatchBoundsStage];
    uint32_t boundsStageCount = 0;
    for (size_t i = begin; i < end; ++i)
    {
        const InstanceWrite& write = writes[i];
        RowWriteOutcome& outcome = m_RowWriteOutcomes[i];
        outcome.InstanceIndex = write.InstanceIndex;
        if (write.InstanceIndex >= rowCount)
        {
            exceptions.push_back(i);
            continue;
        }
        GPUInstance& row = m_Instances[write.InstanceIndex];
        if (std::memcmp(&row, &write.Instance, sizeof(GPUInstance)) == 0)
            continue;
        outcome.OldMaterialIndex = row.materialIndex;
        outcome.OldMeshIndex = row.meshIndex;
        outcome.OldMirrored = (row.flags & kInstanceFlagMirrored) != 0u;
        outcome.NewMaterialIndex = write.Instance.materialIndex;
        outcome.NewMeshIndex = write.Instance.meshIndex;
        outcome.NewMirrored = (write.Instance.flags & kInstanceFlagMirrored) != 0u;
        outcome.OldSkinned = ReadsSkinPalette(row);
        outcome.NewSkinned = ReadsSkinPalette(write.Instance);
        anyChanged = true;
        if (outcome.OldMaterialIndex != outcome.NewMaterialIndex || outcome.OldMeshIndex != outcome.NewMeshIndex ||
            outcome.OldMirrored != outcome.NewMirrored || outcome.OldSkinned != outcome.NewSkinned)
            exceptions.push_back(i);
        InstanceBoundsBlocks::BlockChange boundsChange;
        if (ClassifyRowBounds(write.InstanceIndex, row, write.Instance, boundsChange))
            StageRowBatchBounds(boundsStage, boundsStageCount, boundsChange);
        row = write.Instance;
        if (m_ScatterHotEnabled && write.InstanceIndex < m_ScatterHot.size())
            m_ScatterHot[write.InstanceIndex] = MakeScatterHot(write.Instance);

        if (logChangedSlots)
        {
            if (changedSlotCount == kRowBatchWordStage)
            {
                AppendRowBatchChangedSlots(changedSlots, changedSlotCount);
                changedSlotCount = 0;
            }
            changedSlots[changedSlotCount++] = write.InstanceIndex;
        }

        const uint32_t word = write.InstanceIndex / 64u;
        for (uint32_t s = 0; s < m_FramesInFlight; ++s)
        {
            if (m_InstanceDirtyAllSlots[s])
                continue;
            if (!SetInstanceDirtyBit(m_InstanceDirtyBits[s], write.InstanceIndex))
                continue;
            if (newWordCount[s] == kRowBatchWordStage)
            {
                AppendRowBatchWords(s, newWords[s], newWordCount[s]);
                newWordCount[s] = 0;
            }
            newWords[s][newWordCount[s]++] = word;
        }
    }
    for (uint32_t s = 0; s < m_FramesInFlight; ++s)
        if (newWordCount[s] != 0)
            AppendRowBatchWords(s, newWords[s], newWordCount[s]);
    if (!exceptions.empty() || anyChanged)
    {
        std::lock_guard lock(m_RowBatchMutex);
        for (uint32_t slotIdx = 0; slotIdx < changedSlotCount; ++slotIdx)
            RecordChangedInstanceSlot(changedSlots[slotIdx]);
        m_RowBatchExceptions.insert(m_RowBatchExceptions.end(), exceptions.begin(), exceptions.end());
        m_RowBatchAnyChanged = m_RowBatchAnyChanged || anyChanged;
        for (uint32_t stageIdx = 0; stageIdx < boundsStageCount; ++stageIdx)
            m_WorldBounds.Merge(boundsStage[stageIdx]);
    }
}

void GPUScene::StageRowBatchBounds(InstanceBoundsBlocks::BlockChange* stage, uint32_t& count,
                                   const InstanceBoundsBlocks::BlockChange& change)
{
    // Rows of one block often come in a run: they share one entry.
    if (count != 0u && stage[count - 1u].Block == change.Block)
    {
        stage[count - 1u].Combine(change);
        return;
    }
    if (count == kRowBatchBoundsStage)
    {
        std::lock_guard lock(m_RowBatchMutex);
        for (uint32_t i = 0; i < count; ++i)
            m_WorldBounds.Merge(stage[i]);
        count = 0;
    }
    stage[count++] = change;
}

bool GPUScene::ClassifyRowBounds(uint32_t instanceIndex, const GPUInstance& oldRow, const GPUInstance& newRow,
                                 InstanceBoundsBlocks::BlockChange& change) const
{
    // A free slot does not count, and an equal sphere leaves the box as it is.
    if (m_FreeInstanceSlots.IsSet(instanceIndex) || SameWorldBoxFields(oldRow, newRow))
        return false;
    return m_WorldBounds.Classify(instanceIndex, InstanceWorldBox(oldRow), InstanceWorldBox(newRow), change);
}

void GPUScene::NoteRowBounds(uint32_t instanceIndex, const GPUInstance& oldRow, const GPUInstance& newRow)
{
    InstanceBoundsBlocks::BlockChange change;
    if (ClassifyRowBounds(instanceIndex, oldRow, newRow, change))
        m_WorldBounds.Merge(change);
}

void GPUScene::ApplyWorldBounds()
{
    m_WorldBounds.Apply(static_cast<uint32_t>(m_Instances.size()));
}

void GPUScene::AppendRowBatchWords(uint32_t slot, const uint32_t* words, uint32_t count)
{
    std::lock_guard lock(m_RowBatchMutex);
    m_InstanceDirtyWords[slot].insert(m_InstanceDirtyWords[slot].end(), words, words + count);
}

void GPUScene::EnableChangedSlotLog()
{
    assert(!m_RowBatchInFlight.load(std::memory_order_relaxed) &&
           "GPUScene::EnableChangedSlotLog during UpdateInstances");
    if (m_ChangedSlotLogEnabled)
        return;
    m_ChangedSlotLog.assign(kChangedSlotLogRetention, 0u);
    m_ChangedSlotLogCount += 1u;
    m_ChangedSlotLogStart = m_ChangedSlotLogCount;
    m_ChangedSlotLogEnabled = true;
}

void GPUScene::RecordChangedInstanceSlot(uint32_t instanceIndex)
{
    if (!m_ChangedSlotLogEnabled)
        return;
    assert(m_ChangedSlotLog.size() == kChangedSlotLogRetention);
    m_ChangedSlotLog[m_ChangedSlotLogCount & (kChangedSlotLogRetention - 1u)] = instanceIndex;
    ++m_ChangedSlotLogCount;
    if (m_ChangedSlotLogCount - m_ChangedSlotLogStart > kChangedSlotLogRetention)
        m_ChangedSlotLogStart = m_ChangedSlotLogCount - kChangedSlotLogRetention;
}

void GPUScene::AppendRowBatchChangedSlots(const uint32_t* slots, uint32_t count)
{
    std::lock_guard lock(m_RowBatchMutex);
    for (uint32_t i = 0; i < count; ++i)
        RecordChangedInstanceSlot(slots[i]);
}

void GPUScene::RemoveInstance(uint32_t instanceIndex)
{
    // Delegate to the batched path so the invariant-heavy remove logic lives in
    // one place and single/batched behavior can't drift.
    RemoveInstances(std::span<const uint32_t>(&instanceIndex, 1));
}

void GPUScene::RemoveInstances(std::span<const uint32_t> instanceIndices)
{
    assert(!m_RowBatchInFlight.load(std::memory_order_relaxed) &&
           "GPUScene::RemoveInstances during UpdateInstances: a release hook ran inside the extraction "
           "wave; structural changes must go through the world's command buffer");
    if (instanceIndices.empty())
        return;

    // Dense free-membership already folds duplicates in O(1), so walk the
    // caller's span without an allocating copy (including single removals).
    // The free set and the final rows do not depend on the order of the span.
    bool anyRemoved = false;
    const GPUInstance tombstone = MakeTombstoneInstance();
    for (uint32_t index : instanceIndices)
    {
        if (index >= m_Instances.size())
        {
            Logger::Log::Warning("GPUScene: Invalid instance index {}", index);
            continue;
        }
        // A slot that is already free (this call or a prior one) is skipped.
        if (m_FreeInstanceSlots.IsSet(index))
            continue;

        // Read the outgoing pair before tombstoning. A row that is already a
        // tombstone (disable-then-delete: ClearMeshGpuInstance wrote it via
        // UpdateInstance) is untracked and decrements nothing.
        m_BatchRegistry.OnInstanceRemoved(m_Instances[index].materialIndex,
                                          m_Instances[index].meshIndex,
                                          (m_Instances[index].flags & kInstanceFlagMirrored) != 0u);

        const GPUInstance& outgoing = m_Instances[index];
        m_ReleasedInstances[GetReleasedSlotCount() % kReleasedInstanceRetention] = outgoing;
        NoteRowBounds(index, outgoing, tombstone);
        NoteSkinnedRow(index, ReadsSkinPalette(outgoing), false);
        m_Instances[index] = tombstone;
        // Mirror the tombstone (meshIndex=0xFFFFFFFF self-rejects in the scatter).
        if (m_ScatterHotEnabled && index < m_ScatterHot.size())
            m_ScatterHot[index] = MakeScatterHot(m_Instances[index]);
        MarkInstanceDirtyAllSlots(index);
        if (m_ChangedSlotLogEnabled)
            RecordChangedInstanceSlot(index);
        m_FreeInstanceSlots.Set(index);
        m_ReleaseLog.push_back(index);
        if (m_InstanceCount > 0)
            --m_InstanceCount;
        anyRemoved = true;
    }

    if (!anyRemoved)
        return;

    // Bounded retention: drop the older half once the log doubles its window,
    // so a trim is amortized O(1) per entry.
    if (m_ReleaseLog.size() > 2u * kReleaseLogRetention)
    {
        const std::size_t dropped = m_ReleaseLog.size() - kReleaseLogRetention;
        m_ReleaseLog.erase(m_ReleaseLog.begin(), m_ReleaseLog.begin() + static_cast<std::ptrdiff_t>(dropped));
        m_ReleaseLogStart += dropped;
    }

    // Single trailing-trim pass: strip the maximal suffix of free slots so the
    // instance array (and its mirrors) shrink back to one past the highest live row.
    const uint32_t trimmedSize = m_FreeInstanceSlots.TrimTrailingSet();
    m_Instances.erase(m_Instances.begin() + static_cast<std::ptrdiff_t>(trimmedSize), m_Instances.end());
    if (m_ScatterHotEnabled && m_ScatterHot.size() > trimmedSize)
        m_ScatterHot.erase(m_ScatterHot.begin() + static_cast<std::ptrdiff_t>(trimmedSize), m_ScatterHot.end());
    assert(m_FreeInstanceSlots.GetSize() == m_Instances.size() &&
           "GPUScene: the free set and the rows are size-locked");

    m_InstancesDirty = true;
    // After the trim: a block past the last row becomes empty.
    ApplyWorldBounds();
    for (uint32_t s = 0; s < m_FramesInFlight; ++s) m_InstancesDirtySlots[s] = true;
}

bool GPUScene::ReadReleasedSlotsSince(uint64_t cursor, std::vector<uint32_t>& out) const
{
    out.clear();
    if (cursor < m_ReleaseLogStart)
        return false;
    const uint64_t end = GetReleasedSlotCount();
    if (cursor > end)
        return false;
    const auto first = m_ReleaseLog.begin() + static_cast<std::ptrdiff_t>(cursor - m_ReleaseLogStart);
    out.assign(first, m_ReleaseLog.end());
    return true;
}

bool GPUScene::ForEachReleasedInstanceSince(uint64_t cursor, FunctionRef<void(const GPUInstance&)> visit) const
{
    const uint64_t end = GetReleasedSlotCount();
    if (cursor < m_ReleaseLogStart || cursor > end || end - cursor > kReleasedInstanceRetention)
        return false;
    for (uint64_t release = cursor; release < end; ++release)
        visit(m_ReleasedInstances[release % kReleasedInstanceRetention]);
    return true;
}

bool GPUScene::ReadChangedInstanceSlotsSince(uint64_t cursor, std::vector<uint32_t>& outSlots) const
{
    outSlots.clear();
    if (!m_ChangedSlotLogEnabled)
        return false;
    if (cursor < m_ChangedSlotLogStart || cursor > m_ChangedSlotLogCount)
        return false;
    const uint64_t count = m_ChangedSlotLogCount - cursor;
    if (count > kChangedSlotLogRetention || m_ChangedSlotLog.size() < kChangedSlotLogRetention)
        return false;
    outSlots.reserve(static_cast<size_t>(count));
    constexpr uint64_t kMask = kChangedSlotLogRetention - 1u;
    for (uint64_t i = cursor; i < m_ChangedSlotLogCount; ++i)
        outSlots.push_back(m_ChangedSlotLog[i & kMask]);
    return true;
}

void GPUScene::DrainPrevVisibleResetSlots(std::vector<uint32_t>& outSlots)
{
    // Ping-pong the buffers so neither side reallocates in steady state: outSlots
    // is emptied (capacity kept) then swapped with the queue, leaving the queue
    // holding outSlots' freed buffer.
    outSlots.clear();
    outSlots.swap(m_PrevVisibleResetSlots);
}

void GPUScene::BumpInstanceContinuityStamp(uint32_t instanceIndex)
{
    if (instanceIndex >= m_InstanceContinuityStamps.size())
    {
        Logger::Log::Warning("GPUScene: Invalid instance index {}", instanceIndex);
        return;
    }
    AdvanceContinuityStamp(instanceIndex);
    if (m_ChangedSlotLogEnabled)
        RecordChangedInstanceSlot(instanceIndex);
}

void GPUScene::AdvanceContinuityStamp(uint32_t instanceIndex)
{
    if (instanceIndex < m_InstanceContinuityStamps.size())
        ++m_InstanceContinuityStamps[instanceIndex];
    else
        m_InstanceContinuityStamps.push_back(1u);
    m_ContinuityResetSlots.push_back(instanceIndex);
}

std::vector<uint32_t> GPUScene::DrainContinuityResetSlots()
{
    std::vector<uint32_t> drained;
    drained.swap(m_ContinuityResetSlots);
    return drained;
}

uint32_t GPUScene::AddMesh(const GPUMesh& mesh)
{
    ReserveGeometric(m_FreeMeshSlots, m_Meshes.size() + (m_FreeMeshSlots.empty() ? 1 : 0));
    uint32_t index = AllocateMeshSlot();

    if (index < m_Meshes.size())
    {
        m_Meshes[index] = mesh;
    }
    else
    {
        m_Meshes.push_back(mesh);
    }

    m_MeshCount++;
    m_MeshesDirty = true;
    for (uint32_t s = 0; s < m_FramesInFlight; ++s) m_MeshesDirtySlots[s] = true;

    return index;
}

void GPUScene::UpdateMesh(uint32_t meshIndex, const GPUMesh& mesh)
{
    if (meshIndex >= m_Meshes.size())
    {
        Logger::Log::Warning("GPUScene: Invalid mesh index {}", meshIndex);
        return;
    }

    m_Meshes[meshIndex] = mesh;
    m_MeshesDirty = true;
    for (uint32_t s = 0; s < m_FramesInFlight; ++s) m_MeshesDirtySlots[s] = true;
}

void GPUScene::RemoveMesh(uint32_t meshIndex)
{
    if (meshIndex >= m_Meshes.size())
    {
        Logger::Log::Warning("GPUScene: Invalid mesh index {}", meshIndex);
        return;
    }

    // Zero-fill the slot so any GPU read before the slot is reused sees a
    // well-defined empty record. Avoid double-free by treating a row whose
    // count fields are already zero as already-freed.
    if (m_Meshes[meshIndex].indexCount == 0 && m_Meshes[meshIndex].vertexCount == 0)
        return;
    m_Meshes[meshIndex] = GPUMesh{};

    FreeMeshSlot(meshIndex);
    if (m_MeshCount > 0)
        --m_MeshCount;
    m_MeshesDirty = true;
    for (uint32_t s = 0; s < m_FramesInFlight; ++s) m_MeshesDirtySlots[s] = true;
}

void GPUScene::BeginFrame()
{
    AdvanceFrameSlot();
    UpdateGPUBuffers();
}

void GPUScene::AdvanceFrameSlot()
{
    m_FrameIndex++;
    const uint32_t deviceFrameIndex = m_Device->GetFrameIndex();
    m_FrameSlot = deviceFrameIndex % m_FramesInFlight;
    const uint64_t deviceFrame = m_DeviceFrames.Tick(deviceFrameIndex);
    if (deviceFrame != m_RetiredSlotBuffersFrame)
    {
        m_RetiredSlotBuffersFrame = deviceFrame;
        m_RetiredSlotBuffers.Tick(*m_Device);
    }
}

void GPUScene::EndFrame()
{
    // Reset dirty flags
    m_InstancesDirty = false;
    m_MeshesDirty = false;
}

// ── RenderGraph arm ──────────────────────────────────────────────────────────────────

GPUScene::GPUSceneFrameRG GPUScene::ImportFrameResources(RenderGraph::RGFrame& frame) const
{
    GPUSceneFrameRG out;
    out.Instances = frame.ImportExternalBuffer("GPUScene.Instances", GetInstanceBuffer());
    if (BufferHandle hot = GetScatterHotBuffer(); hot.IsValid())
        out.ScatterHot = frame.ImportExternalBuffer("GPUScene.ScatterHot", hot);
    if (BufferHandle farSpheres = GetFarSphereBuffer(); farSpheres.IsValid())
        out.FarSpheres = frame.ImportExternalBuffer("GPUScene.FarSpheres", farSpheres);
    out.Meshes = frame.ImportExternalBuffer("GPUScene.Meshes", GetMeshBuffer());
    return out;
}

void GPUScene::ScheduleCullingPassForRange(RenderGraph::RGFrame& frame, const GPUSceneFrameRG& sceneRG,
                                           RenderGraph::RGBuffer visibility, uint32_t visibilityTotalBytes,
                                           uint32_t visibilityOffsetElements,
                                           uint32_t firstInstance, uint32_t instanceCount,
                                           const GPUCullingData& cullingData,
                                           const CullDeformationMargins& margins, uint64_t sliceStableKey)
{
    if (!m_CullingPipeline.IsValid())
    {
        CreateCullingPipeline();
        if (!m_CullingPipeline.IsValid())
            return;
    }
    const uint32_t sliceOffsets[1] = {visibilityOffsetElements};
    ScheduleCullingPassImpl(frame, sceneRG, visibility, visibilityTotalBytes, m_CullingPipeline,
                            sliceOffsets, /*viewCount=*/1u, firstInstance, instanceCount,
                            cullingData, margins, sliceStableKey);
}

void GPUScene::ScheduleCullingPassForCascadeGroup(RenderGraph::RGFrame& frame, const GPUSceneFrameRG& sceneRG,
                                                  RenderGraph::RGBuffer visibility, uint32_t visibilityTotalBytes,
                                                  const uint32_t* sliceOffsetsElements, uint32_t viewCount,
                                                  uint32_t firstInstance, uint32_t instanceCount,
                                                  const GPUCullingData& cullingData,
                                                  const CullDeformationMargins& margins, uint64_t groupStableKey)
{
    if (instanceCount == 0u || viewCount == 0u)
        return;
    if (viewCount > kMaxViewsPerCullingDispatch)
        viewCount = kMaxViewsPerCullingDispatch;

    // Single-cascade groups are degenerate — fall back to the single-view PSO
    // so we don't lazy-compile a redundant N=1 variant.
    PipelineHandle pso;
    if (viewCount == 1u)
    {
        if (!m_CullingPipeline.IsValid())
        {
            CreateCullingPipeline();
            if (!m_CullingPipeline.IsValid())
                return;
        }
        pso = m_CullingPipeline;
    }
    else
    {
        pso = GetOrCreateCascadeCullingPipeline(viewCount);
        if (!pso.IsValid())
            return;
    }
    ScheduleCullingPassImpl(frame, sceneRG, visibility, visibilityTotalBytes, pso,
                            sliceOffsetsElements, viewCount, firstInstance, instanceCount,
                            cullingData, margins, groupStableKey);
}

void GPUScene::ScheduleCullingPassImpl(RenderGraph::RGFrame& frame, const GPUSceneFrameRG& sceneRG,
                                       RenderGraph::RGBuffer visibility, uint32_t visibilityTotalBytes,
                                       PipelineHandle pipeline,
                                       const uint32_t* sliceOffsetsElements, uint32_t viewCount,
                                       uint32_t firstInstance, uint32_t instanceCount,
                                       const GPUCullingData& cullingData,
                                       const CullDeformationMargins& margins, uint64_t sliceStableKey)
{
    if (!visibility.IsValid() || !pipeline.IsValid() || !margins.Valid() || instanceCount == 0u ||
        viewCount == 0u)
        return;

    // Per-dispatch params written NOW, at declaration, into the frame's upload
    // ring (256-aligned ≥ minStorageBufferOffsetAlignment). The old arm's
    // 256-slot grid, slot indices, and exec-time UpdateBuffer all dissolve.
    auto cd = frame.AllocUpload<GPUCullingData>();
    if (!cd.Valid())
        return;
    *cd.Ptr = cullingData;
    cd.Ptr->instanceCount = instanceCount;
    cd.Ptr->firstInstance = firstInstance;

    char passName[64];
    std::snprintf(passName, sizeof(passName), "GPUCulling.View%u.C%u",
                  static_cast<uint32_t>(sliceStableKey >> 16),
                  static_cast<uint32_t>(sliceStableKey & 0xFFFF)); // arena-copied by AddPass

    CullingPushConstants pc{};
    pc.instanceCount = instanceCount;
    for (uint32_t c = 0; c < kMaxViewsPerCullingDispatch; ++c)
        pc.sliceOffsets[c] = (c < viewCount) ? sliceOffsetsElements[c] : 0u;

    const size_t kMinInstanceBufferSize = 1024;
    const size_t instBytes =
        std::max(kMinInstanceBufferSize, static_cast<size_t>(GetInstanceCapacity()) * sizeof(GPUInstance));

    // Graphics queue deliberately (slice-2 decision D1): the old graph recorded
    // these inline on the graphics CL; AddComputePass would smuggle in real
    // async compute + cross-queue semaphores. Flip-to-compute is a post-gate-2
    // experiment.
    frame.AddPass(passName, static_cast<int32_t>(PassPhase::kEarlySetup),
                  [&](RenderGraph::RGPassBuilder& p)
                  {
                      // Meshes deliberately not declared: frustum_culling.comp
                      // never reads it (the old declaration existed only for
                      // import-name dedup).
                      p.Read(sceneRG.Instances);
                      p.Write(visibility);
                  },
                  [pipeline, setDesc = &m_CullingSetDesc, cdBuf = cd.Buffer, cdOff = cd.Offset,
                   instances = sceneRG.Instances, visibility, margins, pc, instBytes, visibilityTotalBytes,
                   instanceCount](RenderGraph::RGContext& ctx)
                  {
                      DescriptorSetHandle set = ctx.GetDevice()->CreateDescriptorSet(*setDesc);
                      if (!set.IsValid())
                          return;
                      // Explicit byte sizes everywhere — range=0 semantics are
                      // contested between backends (slice-2 risk R1).
                      ctx.GetDevice()->UpdateStorageBufferBinding(set, 0, ctx.GetBuffer(instances), 0,
                                                                  instBytes);
                      ctx.GetDevice()->UpdateStorageBufferBinding(set, 1, cdBuf, cdOff,
                                                                  sizeof(GPUCullingData));
                      ctx.GetDevice()->UpdateStorageBufferBinding(set, 2, ctx.GetBuffer(visibility), 0,
                                                                  visibilityTotalBytes);
                      ctx.GetDevice()->UpdateStorageBufferBinding(set, 3, margins.Buffer, margins.Offset,
                                                                  margins.Bytes);
                      ctx.Cmd->SetPipeline(pipeline);
                      ctx.Cmd->BindDescriptorSet(0, set, pipeline);
                      ctx.Cmd->SetPushConstants(pc);
                      ctx.Cmd->Dispatch((instanceCount + 63u) / 64u, 1, 1);
                  });
}


void GPUScene::CreateBuffers()
{
    Logger::Log::Debug("GPUScene: creating GPU buffers");

    // Fresh (or re-provisioned) physicals: whatever GPU content existed is
    // gone, so the elision epoch must advance even with no CPU dirty bits.
    ++m_ContentEpoch;

    // Mesh metadata table: one GPUMesh row per declared mesh slot. What keeps
    // an upload inside the allocation is this size TOGETHER WITH the row clamp
    // in UpdateGPUBuffers; the size alone bounds nothing.
    //
    // The instance buffers grow with the rows (GrowInstanceBuffers); AddInstance
    // refuses a row past the instance row limit, so no instance row is clamped.
    for (uint32_t i = 0; i < m_FramesInFlight; ++i)
    {
        CreateInstanceBuffers(i);
        {
            BufferDesc d{};
            const size_t kMinMeshBufferSize = 1024;
            const size_t maxMeshBytes = static_cast<size_t>(m_MaxMeshes) * sizeof(GPUMesh);
            d.size = std::max(kMinMeshBufferSize, maxMeshBytes);
            d.usage = static_cast<uint32_t>(BufferUsage::Vertex | BufferUsage::Index | BufferUsage::Storage | BufferUsage::TransferDst);
            d.memoryUsage = BufferMemoryUsage::Upload;
            d.flags = BufferCreateFlags::FrameSlotted;
            d.debugName = "GPUScene_MeshBuffer_PerFrame";
            m_Frames[i].meshBuffer = m_Device->CreateBuffer(d);
        }
    }

    Logger::Log::Debug("GPUScene: GPU buffers created");
}

void GPUScene::CreateInstanceBuffers(uint32_t slot)
{
    GPUSceneFrameResources& frame = m_Frames[slot];
    {
        const size_t kMinInstanceBufferSize = 1024;
        // ShaderDeviceAddress: instanced vertex shaders read this through GL_EXT_buffer_reference
        // (instance_io.glsl GE_INSTANCED path). Without BDA, consumers bind it as an SSBO.
        uint32_t usage = static_cast<uint32_t>(BufferUsage::Vertex | BufferUsage::Storage | BufferUsage::TransferDst);
        if (m_Device->GetCapabilities().supportsBufferDeviceAddress)
            usage |= static_cast<uint32_t>(BufferUsage::ShaderDeviceAddress);
        frame.instanceBuffer = CreateSlotBuffer(*m_Device, kMinInstanceBufferSize, sizeof(GPUInstance),
                                                frame.instanceCapacity, usage, "GPUScene_InstanceBuffer_PerFrame");
    }
    // Coalesced scatter-hot mirror (40 B/instance), read by the scatter compute through a
    // descriptor binding and uploaded on the same runs as the instance buffer.
    if (m_ScatterHotEnabled)
    {
        const size_t kMinScatterHotBufferSize = 256;
        frame.scatterHotBuffer = CreateSlotBuffer(
            *m_Device, kMinScatterHotBufferSize, sizeof(GPUInstanceScatterHot), frame.instanceCapacity,
            static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst), "GPUScene_ScatterHotBuffer_PerFrame");
    }
    if (!m_FarSpheres.empty())
        CreateFarSphereBuffer(slot);
}

void GPUScene::CreateFarSphereBuffer(uint32_t slot)
{
    GPUSceneFrameResources& frame = m_Frames[slot];
    const size_t kMinFarSphereBufferSize = 256;
    frame.farSphereBuffer = CreateSlotBuffer(
        *m_Device, kMinFarSphereBufferSize, sizeof(GPUFarSphere), frame.instanceCapacity,
        static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst), "GPUScene_FarSphereBuffer_PerFrame");
}

bool GPUScene::GrowInstanceBuffers(uint32_t rowCount)
{
    GPUSceneFrameResources& frame = m_Frames[m_FrameSlot];
    const uint32_t previousCapacity = frame.instanceCapacity;
    RetireSlotBuffers(m_RetiredSlotBuffers, frame);
    // A slot whose last growth failed comes here with no buffers and can hold fewer rows than its capacity.
    frame.instanceCapacity = std::clamp(std::bit_ceil(rowCount), previousCapacity, m_MaxInstances);
    CreateInstanceBuffers(m_FrameSlot);
    m_InstanceDirtyAllSlots[m_FrameSlot] = true;
    ++m_ContentEpoch;
    const bool farSpheres = !m_FarSpheres.empty();
    if (!frame.instanceBuffer.IsValid() || (m_ScatterHotEnabled && !frame.scatterHotBuffer.IsValid()) ||
        (farSpheres && !frame.farSphereBuffer.IsValid()))
    {
        if (!m_InstanceGrowthFailureReported)
            Logger::Log::Error(
                "GPUScene: the device could not allocate frame slot {}'s instance buffers for {} rows ({} B); no row "
                "reaches the GPU in this slot until an allocation succeeds. The slot tries again at its next upload. "
                "Free GPU memory, for example by closing other programs that use the GPU, or remove renderers from "
                "the scene.",
                m_FrameSlot, frame.instanceCapacity,
                static_cast<uint64_t>(frame.instanceCapacity) *
                    (sizeof(GPUInstance) + (m_ScatterHotEnabled ? sizeof(GPUInstanceScatterHot) : 0u) +
                     (farSpheres ? sizeof(GPUFarSphere) : 0u)));
        m_InstanceGrowthFailureReported = true;
        // No pass imported the buffers that this growth made, so they go at once.
        FreeSlotBuffers(*m_Device, frame);
        frame.instanceCapacity = previousCapacity;
        return false;
    }
    m_InstanceGrowthFailureReported = false;
    Logger::Log::Info("GPUScene: frame slot {} instance capacity {} -> {} for {} rows", m_FrameSlot,
                      previousCapacity, frame.instanceCapacity, rowCount);
    return true;
}

void GPUScene::UpdateGPUBuffers()
{
    // The row-limit episode ends at an update that finds room in a frame that refused no row, whatever the
    // order of the frame's frees and adds. A freed tail slot is trimmed, not listed.
    const bool hasRoom = m_FreeInstanceSlots.GetSetCount() != 0u || m_Instances.size() < m_MaxInstances;
    if (hasRoom && m_InstanceRowRefusedFrame != m_FrameIndex)
        m_InstanceRowLimitReported = false;

    // Content-epoch bump BEFORE the per-array uploads: any slot flush this
    // frame advances the generation the elision gates key on (the epoch quiets
    // only once the whole slot ring converged — see GetContentEpoch).
    if (IsDirty())
        ++m_ContentEpoch;

    // Upload to the current frame slot only; the other slots retain their own
    // data and converge via their own dirty-instance bits. A slot with no instance
    // buffer lost its last growth to a failed allocation: it tries again here, and
    // it stays dirty while the growth fails.
    const uint32_t instanceTotal = static_cast<uint32_t>(m_Instances.size());
    const GPUSceneFrameResources& uploadFrame = m_Frames[m_FrameSlot];
    const bool needsGrowth = instanceTotal > uploadFrame.instanceCapacity || !uploadFrame.instanceBuffer.IsValid();
    if (m_InstancesDirtySlots[m_FrameSlot] && (!needsGrowth || GrowInstanceBuffers(instanceTotal)))
    {
        m_InstanceUploadRanges.clear();
        m_ScatterHotUploadRanges.clear();
        m_FarSphereUploadRanges.clear();
        uint64_t uploadedBytes = 0;

        auto uploadRange = [&](uint32_t firstInstance, uint32_t instanceCount)
        {
            if (instanceCount == 0)
                return;
            const size_t offset = static_cast<size_t>(firstInstance) * sizeof(GPUInstance);
            const size_t bytes = static_cast<size_t>(instanceCount) * sizeof(GPUInstance);
            const GPUInstance* src = m_Instances.data() + firstInstance;
            m_InstanceUploadRanges.push_back({offset, bytes, src});
            uploadedBytes += bytes;

            // Mirror the same run into the compact scatter-hot buffer so the
            // mirror's per-frame bytes stay at 40/240 of the instance bytes.
            if (m_ScatterHotEnabled)
            {
                const size_t hotOffset =
                    static_cast<size_t>(firstInstance) * sizeof(GPUInstanceScatterHot);
                const size_t hotBytes =
                    static_cast<size_t>(instanceCount) * sizeof(GPUInstanceScatterHot);
                m_ScatterHotUploadRanges.push_back(
                    {hotOffset, hotBytes, m_ScatterHot.data() + firstInstance});
                uploadedBytes += hotBytes;
            }
            if (!m_FarSpheres.empty())
            {
                const size_t farOffset = static_cast<size_t>(firstInstance) * sizeof(GPUFarSphere);
                const size_t farBytes = static_cast<size_t>(instanceCount) * sizeof(GPUFarSphere);
                m_FarSphereUploadRanges.push_back({farOffset, farBytes, m_FarSpheres.data() + firstInstance});
                uploadedBytes += farBytes;
            }
        };

        // AddInstance refuses a row past the limit, so a grown buffer holds every row.
        assert(m_Instances.size() <= m_MaxInstances && "GPUScene holds a row past its instance row limit");
        // The far spheres cover every row that a run uploads. A slot that gets its far sphere buffer now uploads
        // every row once.
        if (!m_FarSpheres.empty())
        {
            if (m_FarSpheres.size() < instanceTotal)
                m_FarSpheres.resize(instanceTotal, GPUFarSphere{});
            if (!m_Frames[m_FrameSlot].farSphereBuffer.IsValid())
            {
                CreateFarSphereBuffer(m_FrameSlot);
                m_InstanceDirtyAllSlots[m_FrameSlot] = true;
                const bool failed = !m_Frames[m_FrameSlot].farSphereBuffer.IsValid();
                if (failed && !m_FarSphereBufferFailureReported[m_FrameSlot])
                    Logger::Log::Error(
                        "GPUScene: the device could not allocate frame slot {}'s far sphere buffer for {} rows ({} B), "
                        "so impostors in this slot switch on wrong data. Free GPU memory, for example by closing other "
                        "programs that use the GPU; the slot tries again at its next upload.",
                        m_FrameSlot, m_Frames[m_FrameSlot].instanceCapacity,
                        static_cast<uint64_t>(m_Frames[m_FrameSlot].instanceCapacity) * sizeof(GPUFarSphere));
                m_FarSphereBufferFailureReported[m_FrameSlot] = failed;
            }
        }
        if (m_InstanceDirtyAllSlots[m_FrameSlot])
        {
            uploadRange(0u, instanceTotal);
        }
        else
        {
            auto& words = m_InstanceDirtyWords[m_FrameSlot];
            std::sort(words.begin(), words.end());
            uint32_t first = 0;
            uint32_t end = 0;
            for (uint32_t word : words)
            {
                uint64_t mask = m_InstanceDirtyBits[m_FrameSlot][word];
                while (mask != 0)
                {
                    const uint32_t bit = static_cast<uint32_t>(std::countr_zero(mask));
                    const uint32_t count = static_cast<uint32_t>(std::countr_one(mask >> bit));
                    const uint32_t next = word * 64u + bit;
                    if (next >= instanceTotal)
                        break; // Trimmed rows have no upload.
                    if (next != end)
                    {
                        uploadRange(first, end - first);
                        first = next;
                    }
                    end = next + std::min(count, instanceTotal - next);
                    const uint32_t consumed = bit + count;
                    mask = consumed == 64u ? 0ull : mask & (~0ull << consumed);
                }
            }
            uploadRange(first, end - first);
        }

        m_Device->UpdateBufferRanges(GetInstanceBuffer(), m_InstanceUploadRanges);
        if (m_ScatterHotEnabled)
            m_Device->UpdateBufferRanges(GetScatterHotBuffer(), m_ScatterHotUploadRanges);
        if (!m_FarSpheres.empty() && GetFarSphereBuffer().IsValid())
            m_Device->UpdateBufferRanges(GetFarSphereBuffer(), m_FarSphereUploadRanges);
        m_InstanceUploadBytesTotal.fetch_add(uploadedBytes, std::memory_order_relaxed);
        for (uint32_t word : m_InstanceDirtyWords[m_FrameSlot])
            m_InstanceDirtyBits[m_FrameSlot][word] = 0;
        m_InstanceDirtyWords[m_FrameSlot].clear();
        m_InstanceDirtyAllSlots[m_FrameSlot] = false;
        m_InstancesDirtySlots[m_FrameSlot] = false;
    }

    // The mesh GPU table holds exactly m_MaxMeshes rows (CreateBuffers sizes it
    // from the declared capacity), so the upload clamps to that row count. Rows
    // past the capacity never reach the GPU — reported once via the latched
    // error, never silently.
    if (m_MeshesDirtySlots[m_FrameSlot] && !m_Meshes.empty())
    {
        const size_t rowCount = std::min(m_Meshes.size(), static_cast<size_t>(m_MaxMeshes));
        if (rowCount < m_Meshes.size() && !m_MeshCapacityErrorLogged)
        {
            m_MeshCapacityErrorLogged = true;
            Logger::Log::Error(
                "GPUScene: {} meshes exceed the declared capacity of {}; rows {}..{} will not "
                "reach the GPU. Raise maxMeshes in GPUScene::Initialize.",
                m_Meshes.size(), m_MaxMeshes, m_MaxMeshes, m_Meshes.size() - 1);
        }
        if (rowCount > 0)
            m_Device->UpdateBuffer(GetMeshBuffer(), 0, rowCount * sizeof(GPUMesh), m_Meshes.data());
        m_MeshesDirtySlots[m_FrameSlot] = false;
    }
}

// Internal helper — load shaderpkg bytes once and cache on the GPUScene.
// Both the default N=1 PSO and every per-N cascade variant use the same
// SPIR-V module; only the specialization constant differs at pipeline-
// creation time. Returns false (after logging once) when the bytes are not
// yet available — callers must NOT latch their creation attempt in that
// case, so a loader environment that becomes ready later still recovers.
bool GPUScene::EnsureCullingShaderBytes()
{
    if (m_CullingShaderBytes)
        return true;

    std::string loadErr;
    std::vector<uint8_t> shaderBytes = LoadComputeStageBytes(
        kFrustumCullingPkg, m_Device->PreferredShaderSource(), g_CullingShaderLoader, &loadErr);
    if (shaderBytes.empty())
    {
        if (!m_CullingShaderLoadFailureLogged)
        {
            Logger::Log::Warning(
                "GPUScene: frustum_culling.shaderpkg unavailable ({}); GPU culling pipeline creation deferred",
                loadErr);
            m_CullingShaderLoadFailureLogged = true;
        }
        return false;
    }
    m_CullingShaderBytes = std::make_shared<const std::vector<uint8_t>>(std::move(shaderBytes));
    return true;
}

void GPUScene::CreateCullingPipeline()
{
    // Attempted lazily on first use. Pipeline creation is latched once the
    // shader bytes are in hand (a device-level create failure won't improve
    // on retry); a missing-bytes failure is NOT latched — see
    // EnsureCullingShaderBytes.
    if (m_CullingPipelineCreationAttempted)
    {
        return;
    }
    const ComputePipelineId id = InternCullingPipeline();
    if (!id.IsValid())
        return;
    m_CullingPipelineCreationAttempted = true;
    m_CullingPipeline = m_Device->GetOrCreateComputePipeline(id);

    if (!m_CullingPipeline.IsValid())
    {
        Logger::Log::Error("GPUScene: failed to create GPU culling pipeline");
    }
}

// A package that the resolver does not find is not asked for: its first use reports it.
bool GPUScene::AsksForCullingPipelinesAhead()
{
    return m_CullsOnGpu && m_Device && m_Device->BuildsPipelineRequestsOffCallingThread() &&
           ShaderPackageResolves(kFrustumCullingPkg);
}

void GPUScene::RequestCullingPipeline()
{
    if (!AsksForCullingPipelinesAhead())
        return;
    if (const ComputePipelineId id = InternCullingPipeline(); id.IsValid() && !m_CullingPipeline.IsValid())
        m_Device->RequestComputePipeline(id);
    for (uint32_t viewCount = 2u; viewCount <= kMaxViewsPerCullingDispatch; ++viewCount)
        if ((m_CascadeViewCountsAskedFor & (1u << viewCount)) != 0u)
            AskForCascadeCullingPipeline(viewCount);
}

void GPUScene::RequestCascadeCullingPipeline(uint32_t viewCount)
{
    if (viewCount < 2u || viewCount > kMaxViewsPerCullingDispatch)
        return;
    if ((m_CascadeViewCountsAskedFor & (1u << viewCount)) != 0u)
        return;
    m_CascadeViewCountsAskedFor |= 1u << viewCount;
    if (AsksForCullingPipelinesAhead())
        AskForCascadeCullingPipeline(viewCount);
}

void GPUScene::AskForCascadeCullingPipeline(uint32_t viewCount)
{
    if (m_CascadeCullingPipelines[viewCount].IsValid())
        return;
    if (const ComputePipelineId id = InternCullingPipelineOfViewCount(viewCount); id.IsValid())
        m_Device->RequestComputePipeline(id);
}

ComputePipelineId GPUScene::InternCullingPipeline()
{
    if (!m_CullingPipelineId.IsValid())
        m_CullingPipelineId = InternCullingPipelineOfViewCount(1u);
    return m_CullingPipelineId;
}

ComputePipelineId GPUScene::InternCullingPipelineOfViewCount(uint32_t viewCount)
{
    if (!EnsureCullingShaderBytes())
        return {};

    ComputePipelineDesc cd{};
    cd.ComputeShader = m_CullingShaderBytes;
    cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(m_CullingSetDesc.layout));
    cd.PushConstants.Size      = sizeof(CullingPushConstants);
    cd.PushConstants.StageMask = kShaderStageCompute;
    const std::string debugName = "GPUCullingPipeline.kViewCount" + std::to_string(viewCount);
    cd.DebugName = debugName;

    // The kViewCount specialization constant sets how many views one dispatch culls.
    SpecializationConstants specConstants;
    constexpr uint32_t kViewCountConstantId = 0u;
    specConstants.AddConstant<uint32_t>(kViewCountConstantId, viewCount);
    cd.Specialization = std::move(specConstants);
    return m_Device->InternComputePipeline(cd);
}

PipelineHandle GPUScene::GetOrCreateCascadeCullingPipeline(uint32_t viewCount)
{
    if (viewCount < 2u || viewCount > kMaxViewsPerCullingDispatch)
        return INVALID_PIPELINE_HANDLE;

    if (m_CascadeCullingPipelines[viewCount].IsValid())
        return m_CascadeCullingPipelines[viewCount];
    if (m_CascadeCullingPipelineAttempted[viewCount])
        return INVALID_PIPELINE_HANDLE;

    // Missing bytes are not latched — retried on a later call once the
    // loader environment is ready (EnsureCullingShaderBytes logs once).
    const ComputePipelineId id = InternCullingPipelineOfViewCount(viewCount);
    if (!id.IsValid())
        return INVALID_PIPELINE_HANDLE;
    m_CascadeCullingPipelineAttempted[viewCount] = true;
    m_CascadeCullingPipelines[viewCount] = m_Device->GetOrCreateComputePipeline(id);

    if (m_CascadeCullingPipelines[viewCount].IsValid())
    {
        Logger::Log::Info("GPUScene: compiled cascade culling PSO N={}", viewCount);
    }
    else
    {
        Logger::Log::Error("GPUScene: FAILED to compile cascade culling PSO N={}", viewCount);
    }
    return m_CascadeCullingPipelines[viewCount];
}

// Note: HZB generation and ownership live under GPUCullingPipeline. GPUScene
// does not create or manage an HZB compute pipeline; it only provides the
// scene data (instances, meshes) consumed by the culling/HZB
// pipeline.

uint32_t GPUScene::AllocateInstanceSlot()
{
    // The lowest free slot keeps the rows packed at the start, so a removal at the end can trim the
    // scan bound. Its cost is one word per level of the free set: 4 words at 2^24 rows.
    const uint32_t slot = m_FreeInstanceSlots.FindLowestSet();
    if (slot != HierarchicalBitSet::kNone)
    {
        m_FreeInstanceSlots.Reset(slot);
        return slot;
    }
    return static_cast<uint32_t>(m_Instances.size());
}

uint32_t GPUScene::AllocateMeshSlot()
{
    if (!m_FreeMeshSlots.empty())
    {
        uint32_t slot = m_FreeMeshSlots.back();
        m_FreeMeshSlots.pop_back();
        return slot;
    }
    return static_cast<uint32_t>(m_Meshes.size());
}

bool GPUScene::GetInstancesWorldBounds(Vector3& outMin, Vector3& outMax) const
{
    assert(!m_RowBatchInFlight.load(std::memory_order_relaxed) &&
           "GPUScene::GetInstancesWorldBounds during UpdateInstances: read the box after the mutators return");
    const Mathematics::AABB& box = m_WorldBounds.RefitBox(
        [this](uint32_t row)
        { return m_FreeInstanceSlots.IsSet(row) ? Mathematics::AABB::Empty() : InstanceWorldBox(m_Instances[row]); });
    if (box.IsEmpty())
        return false; // no live instance has bounds
    outMin = box.min;
    outMax = box.max;
    return true;
}

void GPUScene::ReportInstanceRowLimit()
{
    if (m_InstanceRowLimitReported)
        return;
    m_InstanceRowLimitReported = true;
    Logger::Log::Error("GPUScene: a renderer is not drawn, because the GPU scene holds its limit of {} instance rows "
                       "on this device. Remove renderers from the scene, or combine objects that share a mesh and a "
                       "material into fewer renderers. The debug statistics count the renderers that are not drawn "
                       "(refusedRowCount).",
                       FormatGroupedInteger(m_MaxInstances));
}

void GPUScene::FreeMeshSlot(uint32_t slot)
{
    m_FreeMeshSlots.push_back(slot);
}

// HZB-specific shader creation helpers were removed when HZB ownership moved
// under GPUCullingPipeline. GPUScene no longer constructs an HZB compute
// pipeline directly.

// GPUSceneFactory implementation
std::unique_ptr<GPUScene> GPUSceneFactory::CreateLargeScene(IDevice* device)
{
    auto scene = std::make_unique<GPUScene>(device);
    scene->Initialize(1000000, 100000); // 1M instances, 100K meshes
    scene->SetDebugName("LargeGPUScene");
    return scene;
}

std::unique_ptr<GPUScene> GPUSceneFactory::CreateMediumScene(IDevice* device)
{
    auto scene = std::make_unique<GPUScene>(device);
    scene->Initialize(100000, 10000); // 100K instances, 10K meshes
    scene->SetDebugName("MediumGPUScene");
    return scene;
}

std::unique_ptr<GPUScene> GPUSceneFactory::CreateSmallScene(IDevice* device)
{
    auto scene = std::make_unique<GPUScene>(device);
    scene->Initialize(10000, 1000); // 10K instances, 1K meshes
    scene->SetDebugName("SmallGPUScene");
    return scene;
}

std::unique_ptr<GPUScene> GPUSceneFactory::CreateCustomScene(IDevice* device,
                                                             uint32_t maxInstances,
                                                             uint32_t maxMeshes)
{
    auto scene = std::make_unique<GPUScene>(device);
    scene->Initialize(maxInstances, maxMeshes);
    scene->SetDebugName("CustomGPUScene");
    return scene;
}

} // namespace Rendering
} // namespace GameEngine
