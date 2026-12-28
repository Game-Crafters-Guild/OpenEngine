// DepthDrawPlanCache.h
// The kept draw plans of the depth passes: one plan per pass slot, built by the key walk and the batch lookups of
// RecordDepthOnlyPass, and emitted again in each frame whose plan stamp is equal. RenderServices owns one cache.
#pragma once

#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Memory/ObjectPool.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/WitnessSchedule.h"
#include "Types/FlatMap.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <vector>

namespace GameEngine
{
namespace Rendering
{
struct ShaderMeta;
}

namespace Engine::Renderer
{

// The pipeline that one segment kind of a depth draw packet binds: the handle and the binder's inputs.
struct DepthPacketPipeline
{
    Rendering::PipelineHandle Pipeline{};
    const Rendering::ShaderMeta* Meta = nullptr;
    std::span<const Rendering::DescriptorSetLayoutId> SetLayouts;
    // 0: the binder derives the count from Meta (a composed fragment stage); else the vertex stage's set count.
    uint32_t SetCount = 1u;
    // True for a ready pipeline of the material's current version. The pipeline of an older version, which draws while
    // the current one compiles or builds, is not Resolved.
    bool Resolved = false;

    bool operator==(const DepthPacketPipeline& other) const
    {
        return Pipeline == other.Pipeline && Meta == other.Meta && SetLayouts.data() == other.SetLayouts.data() &&
               SetLayouts.size() == other.SetLayouts.size() && SetCount == other.SetCount &&
               Resolved == other.Resolved;
    }
};

// One entity batch of a depth pass: what the key walk and the batch lookups found for it. The emit reads the
// per-frame values (the draw range, the instance address, the descriptor sets) and draws from it.
struct DepthDrawPacket
{
    // A segment's mirrored bit and crossfading bit select its pipeline (DepthPacketPipelineIndex).
    static constexpr size_t kPipelineCount = 4;

    const Material* BatchMaterial = nullptr;
    uint32_t MaterialIndex = 0;
    uint32_t MeshIndex = 0;
    // The draw range's lookup key (ResolveDrawStreamLookupKey).
    uint32_t ClassKey = 0;
    uint32_t MeshKey = 0;
    Rendering::MeshGPUEntryBindings Bindings{};
    uint32_t IndexCount = 0;
    uint32_t FirstIndex = 0;
    int32_t VertexOffset = 0;
    Rendering::PrimitiveTopology Topology{};
    Rendering::VertexAttributeFlags DepthVertexFlags{};
    Rendering::VertexAttributeFlags DrawVertexFlags{};
    DepthSegmentPipelineChoice Head{};
    Rendering::CullModeFlags CullMode{};
    // The emit of each segment kind fills its element, and keeps it once it is Resolved.
    std::array<DepthPacketPipeline, kPipelineCount> Pipelines{};
};

inline size_t DepthPacketPipelineIndex(bool mirrored, bool crossfading)
{
    return (mirrored ? 1u : 0u) | (crossfading ? 2u : 0u);
}

// The draws of one depth pass in record order: First, the contributors, then AfterContributors.
struct DepthDrawPlan
{
    explicit DepthDrawPlan(std::pmr::memory_resource* resource) : Packets(resource) {}

    std::pmr::vector<DepthDrawPacket> Packets;
    // The packets of DepthPassKeys::First; the rest are of AfterContributors.
    uint32_t FirstCount = 0;
    // Whether each key list held a key: the emit starts the instances profiler scope for each list that did.
    bool FirstHasKeys = false;
    bool AfterHasKeys = false;
    // False when the build or an emit marked an under-draw or met a pipeline that is not ready: such a plan is not
    // kept, so the pass builds again in its next frame, as it did before plans were kept.
    bool Complete = true;

    void Clear()
    {
        Packets.clear();
        FirstCount = 0;
        FirstHasKeys = false;
        AfterHasKeys = false;
        Complete = true;
    }
};

// Every input of a depth pass's build that is not in its slot. A kept plan is emitted only while its stamp equals
// the frame's stamp; the values that change from frame to frame (the draw ranges, the instance address, the
// descriptor sets, the light's matrices) are read at emit and are not inputs.
struct DepthDrawPlanStamp
{
    uint64_t FirstSpanRevision = 0;
    uint64_t AfterSpanRevision = 0;
    uint64_t MaterialDefinitionEpoch = 0;
    uint64_t DrawnStateGeneration = 0;
    uint64_t PipelineReadinessEpoch = 0;
    uint64_t VariantCacheEpoch = 0;
    uint64_t DevicePipelineCacheEpoch = 0;
    uint64_t DevicePipelineInvalidationEpoch = 0;
    uint64_t MeshContentRevision = 0;
    uint64_t MeshResidencyRevision = 0;
    uint64_t MeshPoolGroupWalks = 0;
    uint64_t DeviceRebuildGeneration = 0;
    Rendering::PipelineFormatKey PassFormats{};
    Rendering::CullModeFlags CullMode{};
    Rendering::FrontFace FrontFace{};
    uint32_t RasterizationSamples = 0;
    bool DepthBiasEnable = false;
    bool DepthClampEnable = false;
    bool CompatShaderProfile = false;

    bool operator==(const DepthDrawPlanStamp&) const = default;
};

// Why a kept slot built its plan again: the first stamp input that changed, or the state of the slot.
enum class DepthPlanBuildReason : uint8_t
{
    NewSlot,           // the slot had no complete plan: its first use, or its plan was freed
    Incomplete,        // the last plan marked an under-draw or met a pipeline that was not ready
    Spans,             // a walked key span changed
    Materials,         // a material definition, the material index mapping or a drawn material state changed
    PipelineReadiness, // a pipeline variant published or a cold pipeline turned warm
    PipelineCaches,    // the variant cache or the device pipeline cache evicted, replaced or cleared pipelines
    Meshes,            // mesh content, residency or the pool-group mapping changed
    DeviceRebuild,     // the device was rebuilt
    PassState,         // the pass formats, the raster state or the shader profile changed
    Count
};

class DepthDrawPlanCache;

// The kept plan of one depth pass slot (DepthDrawPlanCache::AcquireSlot). One pass records into a slot in a frame,
// so the slot needs no lock.
struct DepthDrawPlanSlot
{
    explicit DepthDrawPlanSlot(uint64_t key) : Key(key), Plan(std::pmr::get_default_resource()), Witness(key) {}

    uint64_t Key = 0;
    DepthDrawPlan Plan;
    DepthDrawPlanStamp Stamp{};
    // True while Plan is complete and was built under Stamp.
    bool Kept = false;
    // True once a pass built a plan into the slot: a build after that without Kept is of an incomplete plan.
    bool Built = false;
    // True while the slot holds no plan storage, to keep the cache under its byte cap: no pass takes the slot, so
    // its pass builds on the scratch arena. EvictedPackets is the packet count of its last plan.
    bool Evicted = false;
    uint32_t EvictedPackets = 0;
    // The cache frame of the last AcquireSlot.
    uint64_t AcquiredFrame = 0;
    Rendering::WitnessSchedule Witness;
};

// The kept draw plans of the shadow passes (the sun cascades and the area, spot and point shadow faces) and of the
// camera prepass, phases A and B. A declaration takes the slot of its pass on the frame thread (AcquireSlot) and
// passes it to the exec in DepthOnlyPassParamsRG::PlanSlot; the exec, inline or on a record worker, reads and writes
// that slot alone. The plans hold CPU data only: every handle in them belongs to an owner whose revision is in the
// stamp.
class DepthDrawPlanCache
{
  public:
    // The plan bytes that the cache keeps at most. Over the cap, BeginFrame frees idle slots and then evicts the
    // plans of the least recently acquired slots; an evicted slot's pass builds on the scratch arena in each frame
    // until the plan fits under the cap again.
    static constexpr size_t kRetainedByteCap = size_t{4} << 20;
    // Over the cap, a slot that no declaration acquired for more than this many frames is freed whole. Eight frames
    // keep a cascade through the motion plan's turns, which defer each of four cascades to one frame in four.
    static constexpr uint64_t kIdleSlotFrames = 8;

    DepthDrawPlanCache();
    ~DepthDrawPlanCache();
    DepthDrawPlanCache(const DepthDrawPlanCache&) = delete;
    DepthDrawPlanCache& operator=(const DepthDrawPlanCache&) = delete;

    // Once per app frame on the frame thread, before any declaration: drops every kept plan after a device rebuild,
    // frees and evicts over the cap, and gives an evicted slot its storage back when its plan fits under the cap.
    void BeginFrame(uint64_t deviceRebuildGeneration);

    // The slot of the pass of `params`, or null when the pass keeps no plan: the glass tint pass, the
    // deforming-motion pass, the non-occluding prepass, a second pass of the same slot in one frame, or an evicted
    // slot. Frame thread, at declaration.
    DepthDrawPlanSlot* AcquireSlot(const DepthOnlyPassParamsRG& params);

    // True when every reused plan is checked against a fresh build (DebugFast only).
    bool WitnessEveryFrame() const { return m_WitnessEveryFrame; }

    // The work of the depth passes that recorded with this cache, since its construction. Any thread adds to them.
    struct Counters
    {
        std::atomic<uint64_t> Builds{0};          // passes that built their plan
        std::atomic<uint64_t> Reuses{0};          // passes that emitted a kept plan
        std::atomic<uint64_t> Witnesses{0};       // reuses that a witness checked against a fresh build
        std::atomic<uint64_t> KeysWalked{0};      // batch keys that a build walked
        std::atomic<uint64_t> BatchLookups{0};    // batches that a build looked up (mesh entry, bindings, head)
        std::atomic<uint64_t> PipelineResolves{0}; // depth pipelines that a build or an emit resolved
        std::array<std::atomic<uint64_t>, static_cast<size_t>(DepthPlanBuildReason::Count)> BuildsByReason{};
    };
    Counters& GetCounters() { return m_Counters; }

  private:
    friend struct DepthDrawPlanCacheTestAccess;

    static uint64_t SlotKey(const DepthOnlyPassParamsRG& params);
    void FreeSlot(DepthDrawPlanSlot* slot);
    void FreeOverCapPlans();
    void AdmitEvictedSlots();

    FlatMap<uint64_t, DepthDrawPlanSlot*> m_Slots;
    Memory::ObjectPool<DepthDrawPlanSlot> m_SlotPool{"Rendering.DepthDrawPlanSlots"};
    // Reused by BeginFrame for the slots that it orders by their last acquire.
    std::vector<DepthDrawPlanSlot*> m_SlotOrder;
    uint64_t m_Frame = 0;
    uint64_t m_DeviceRebuildGeneration = 0;
    // The bytes of the live slots and their plan storage, measured at the last BeginFrame.
    size_t m_RetainedPlanBytes = 0;
    size_t m_RetainedByteCap = kRetainedByteCap;
    size_t m_EvictedSlots = 0;
    bool m_WitnessEveryFrame = false;
    Counters m_Counters;
};

} // namespace Engine::Renderer
} // namespace GameEngine
