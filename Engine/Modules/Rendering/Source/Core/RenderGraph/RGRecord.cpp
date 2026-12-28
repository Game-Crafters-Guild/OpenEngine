#include "Logger/Logger.h"
#include "Rendering/Core/Pipeline/FramePipelineWork.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

// Engine stage/access mask bits. (Header drags the old RenderGraph.h include
// chain — pruned when the old graph is deleted at Stage 2c.)
#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/QueryPool.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

#ifndef GE_ENABLE_GPU_PROFILING
#define GE_ENABLE_GPU_PROFILING 1
#endif

namespace GameEngine::Rendering::RenderGraph
{

namespace
{

constexpr uint64_t Bit(PipelineStageMask m) { return static_cast<uint64_t>(m); }
constexpr uint64_t Bit(ResourceAccessMask m) { return static_cast<uint64_t>(m); }

// Diagnostic marker names are copied into fixed-size records by the backend
// (the GPU-checkpoint name table interns a truncated copy and keys on it), so a
// name at or past the cap loses its tail. Build "<name>.end" by truncating the
// BASE first and appending the suffix into the reserved space: appending and
// then truncating would give a long pass the same bytes as its own start
// marker, and the two would intern to one record — the end marker would alias
// the very thing it exists to distinguish.
constexpr size_t kPassMarkerNameCapacity = 64;
constexpr char kPassEndMarkerSuffix[] = ".end";

void BuildPassEndMarkerName(const char* name, char (&out)[kPassMarkerNameCapacity])
{
    constexpr size_t kSuffixLength = sizeof(kPassEndMarkerSuffix) - 1;
    constexpr size_t kMaxBaseLength = kPassMarkerNameCapacity - 1 - kSuffixLength;
    size_t baseLength = 0;
    while (baseLength < kMaxBaseLength && name[baseLength] != '\0')
    {
        out[baseLength] = name[baseLength];
        ++baseLength;
    }
    std::memcpy(out + baseLength, kPassEndMarkerSuffix, kSuffixLength + 1);
}

// Diagnostic: feed the global marker ring per pass so a GPU-loss dump
// (DumpRecentDiagnosticMarkers) names the passes in the hung frame. Off by
// default (the ring is a cross-list global; a per-pass write every frame is
// pure overhead outside a hang investigation). Enable with GE_VK_DEBUG_MARKERS.
// GE_VK_GPU_CHECKPOINTS implies it: markers are what carry GPU
// checkpoints, so arming checkpoints without per-pass markers would
// leave every render-graph pass invisible to the executed-side dump.
bool PassDiagnosticMarkersEnabled()
{
    static const bool kEnabled =
        std::getenv("GE_VK_DEBUG_MARKERS") != nullptr || std::getenv("GE_VK_GPU_CHECKPOINTS") != nullptr;
    return kEnabled;
}

// Sets the start marker of a pass (PassDiagnosticMarkersEnabled).
void SetPassStartMarker(CommandList& commands, const char* name)
{
    if (PassDiagnosticMarkersEnabled())
        commands.SetMarker(name);
}

// Closing bracket for the start marker, so a device-loss dump can tell
// "this pass began" from "this pass retired": with only the start
// marker, the newest executed checkpoint names the last pass that was
// ENTERED, which reads as the culprit even when it completed and the
// real fault is in the next pass's work. Set after EndRenderPass.
void SetPassEndMarker(CommandList& commands, const char* name)
{
    if (!PassDiagnosticMarkersEnabled())
        return;
    char endMarker[kPassMarkerNameCapacity];
    BuildPassEndMarkerName(name, endMarker);
    commands.SetMarker(endMarker);
}

// "Everything": the engine has no single all-commands bit; the union is the
// faithful translation of an execution dependency on all prior work.
const uint64_t kAllEngineStages =
    Bit(PipelineStageMask::GraphicsColor) | Bit(PipelineStageMask::GraphicsDepth) |
    Bit(PipelineStageMask::GraphicsVertex) | Bit(PipelineStageMask::GraphicsFragment) |
    Bit(PipelineStageMask::ComputeShader) | Bit(PipelineStageMask::Transfer) |
    Bit(PipelineStageMask::DrawIndirect);

uint64_t ToEngineStageMask(uint32_t s)
{
    if (s & RGStage::BottomOfPipe)
        return kAllEngineStages;
    uint64_t m = 0;
    if (s & RGStage::DrawIndirect)
        m |= Bit(PipelineStageMask::DrawIndirect);
    if (s & (RGStage::VertexInput | RGStage::VertexShader))
        m |= Bit(PipelineStageMask::GraphicsVertex);
    if (s & RGStage::FragmentShader)
        m |= Bit(PipelineStageMask::GraphicsFragment);
    if (s & (RGStage::EarlyFragmentTests | RGStage::LateFragmentTests))
        m |= Bit(PipelineStageMask::GraphicsDepth);
    if (s & RGStage::ColorAttachmentOutput)
        m |= Bit(PipelineStageMask::GraphicsColor);
    if (s & RGStage::ComputeShader)
        m |= Bit(PipelineStageMask::ComputeShader);
    if (s & RGStage::Transfer)
        m |= Bit(PipelineStageMask::Transfer);
    return m; // TopOfPipe-only → 0 → backend derives from state (Undefined → TOP)
}

uint64_t ToEngineAccessMask(uint32_t a)
{
    uint64_t m = 0;
    if (a & RGAccessMask::IndirectRead)
        m |= Bit(ResourceAccessMask::IndirectCommandRead);
    // No dedicated INDEX_READ bit in the engine mask; VertexAttributeRead is the
    // closest read scope on the same stage.
    if (a & (RGAccessMask::IndexRead | RGAccessMask::VertexAttribRead))
        m |= Bit(ResourceAccessMask::VertexAttributeRead);
    if (a & RGAccessMask::UniformRead)
        m |= Bit(ResourceAccessMask::UniformRead);
    if (a & RGAccessMask::ShaderRead)
        m |= Bit(ResourceAccessMask::ShaderRead);
    if (a & RGAccessMask::ShaderWrite)
        m |= Bit(ResourceAccessMask::ShaderWrite);
    if (a & RGAccessMask::ColorWrite)
        m |= Bit(ResourceAccessMask::ColorAttachmentWrite);
    if (a & RGAccessMask::ColorRead)
        m |= Bit(ResourceAccessMask::ColorAttachmentRead);
    if (a & RGAccessMask::DepthRead)
        m |= Bit(ResourceAccessMask::DepthStencilRead);
    if (a & RGAccessMask::DepthWrite)
        m |= Bit(ResourceAccessMask::DepthStencilWrite);
    if (a & RGAccessMask::TransferRead)
        m |= Bit(ResourceAccessMask::TransferRead);
    if (a & RGAccessMask::TransferWrite)
        m |= Bit(ResourceAccessMask::TransferWrite);
    return m;
}

// Representative engine state for buffer barriers (fallback path only — the
// explicit masks above carry the precise scopes).
ResourceState BufferStateFromAccess(uint32_t a)
{
    if (a & RGAccessMask::IndirectRead)
        return ResourceState::IndirectArgs;
    if (a & RGAccessMask::UniformRead)
        return ResourceState::ConstantBuffer;
    if (a & RGAccessMask::IndexRead)
        return ResourceState::IndexBuffer;
    if (a & RGAccessMask::VertexAttribRead)
        return ResourceState::VertexBuffer;
    if (a & RGAccessMask::TransferRead)
        return ResourceState::CopySource;
    if (a & RGAccessMask::TransferWrite)
        return ResourceState::CopyDest;
    if (a & RGAccessMask::ShaderWrite)
        return ResourceState::UnorderedAccess;
    if (a & RGAccessMask::ShaderRead)
        return ResourceState::ShaderResource;
    return ResourceState::Common;
}

// Physical queue ids share the IDevice::QueueType encoding (same order by
// contract): the identity map {0,1,2} = graphics/compute/transfer, and an
// aliased map points logical queues at the family that actually executes them.
IDevice::QueueType ToQueueType(uint8_t physicalQueue)
{
    return static_cast<IDevice::QueueType>(physicalQueue);
}

static_assert(static_cast<uint8_t>(RGQueue::Graphics) == static_cast<uint8_t>(IDevice::QueueType::Graphics) &&
              static_cast<uint8_t>(RGQueue::Compute) == static_cast<uint8_t>(IDevice::QueueType::Compute) &&
              static_cast<uint8_t>(RGQueue::Transfer) == static_cast<uint8_t>(IDevice::QueueType::Transfer));

// The queue that runs a physical queue's submissions. The submission's label can name an
// aliased logical queue; the physical queue is the one that records and submits the commands.
RGQueue ToRGQueue(uint8_t physicalQueue)
{
    return static_cast<RGQueue>(physicalQueue);
}

RenderPassDesc::LoadOp ToLoadOp(RGLoadOp op)
{
    switch (op)
    {
        case RGLoadOp::Load: return RenderPassDesc::LoadOp::Load;
        case RGLoadOp::Clear: return RenderPassDesc::LoadOp::Clear;
        case RGLoadOp::DontCare: return RenderPassDesc::LoadOp::DontCare;
    }
    return RenderPassDesc::LoadOp::Load;
}

RenderPassDesc::StoreOp ToStoreOp(RGStoreOp op)
{
    switch (op)
    {
        case RGStoreOp::DontCare: return RenderPassDesc::StoreOp::DontCare;
        case RGStoreOp::None: return RenderPassDesc::StoreOp::None;
        case RGStoreOp::Store: break;
    }
    return RenderPassDesc::StoreOp::Store;
}

// Appends as much of `part` as fits before the last byte of a `capacity`-byte field; returns the new length.
size_t AppendCut(char* destination, size_t capacity, size_t used, std::string_view part)
{
    const size_t count = std::min(part.size(), capacity - 1 - used);
    std::memcpy(destination + used, part.data(), count);
    return used + count;
}

// Writes "<first>" or "<first>.<second>" into a fixed name field, cut to fit and NUL-terminated.
template <size_t N>
void CopyRowName(char (&destination)[N], std::string_view first, std::string_view second)
{
    size_t used = AppendCut(destination, N, 0, first);
    if (!second.empty())
    {
        used = AppendCut(destination, N, used, ".");
        used = AppendCut(destination, N, used, second);
    }
    destination[used] = '\0';
}

// True when pass `p` declares an access that writes every pixel (RGGraph::WriteEveryPixel). The plan culls the
// writer before such an access, so an idle pass must not declare one.
[[maybe_unused]] bool DeclaresEveryPixelWrite(const RGGraph& graph, RGPassId p)
{
    for (const RGAccessRecord& access : graph.Accesses())
        if (access.Pass == p && access.WritesEveryPixel)
            return true;
    return false;
}

} // namespace

void CrossQueueConsumerSrcScope(RGQueue consumerQueue, uint64_t& outStageMask,
                                uint64_t& outAccessMask)
{
    switch (consumerQueue)
    {
        case RGQueue::Compute:
            outStageMask = Bit(PipelineStageMask::ComputeShader);
            outAccessMask = Bit(ResourceAccessMask::ShaderRead);
            return;
        case RGQueue::Transfer:
            // Shader stages/accesses are invalid on a pure transfer queue.
            outStageMask = Bit(PipelineStageMask::Transfer);
            outAccessMask = Bit(ResourceAccessMask::TransferRead);
            return;
        case RGQueue::Graphics:
            break;
    }
    outStageMask = Bit(PipelineStageMask::GraphicsFragment);
    outAccessMask = Bit(ResourceAccessMask::ShaderRead);
}

RGFrame::~RGFrame()
{
    // Drain own submitted work first: destroying a timeline the GPU still
    // signals is a device-loss class bug (floating-window close path). Graph-
    // scoped — never a device-wide WaitForIdle (MoltenVK multi-window).
    WaitForPendingWork();
    for (uint32_t q = 0; q < kQueueCount; ++q)
        if (m_TimelineCreated[q])
            m_Device->DestroySemaphore(m_QueueTimelines[q]);
}

void RGFrame::SetPhysicalQueueMap(const uint8_t physicalOfLogical[3])
{
    if (std::equal(m_PhysicalQueueOf, m_PhysicalQueueOf + kQueueCount, physicalOfLogical))
        return;
    // Single-queue frames rely on submission order for transient reuse. Finish this stream's
    // outstanding work before a different queue can acquire any of those resources.
    WaitForPendingWork();
    std::copy_n(physicalOfLogical, kQueueCount, m_PhysicalQueueOf);
}

CommandList* RGFrame::GetOrCreateCommandList(uint8_t physicalQueue)
{
    // Stale cached lists from before an in-place device rebuild are dropped in
    // BeginFrame (which also clears the persistent pool) — see m_DeviceRebuildGen.
    //
    // Keyed by PHYSICAL queue: a submission whose passes were declared on an
    // aliased logical queue must record into (and submit on) the family that
    // actually executes it — a render pass recorded into a compute-family
    // command buffer is invalid regardless of the submission plan.
    auto& cl = m_CmdLists[physicalQueue];
    if (!cl)
        cl = m_Device->CreateCommandList(ToQueueType(physicalQueue));
    return cl.get();
}

void RGFrame::EnsureTimeline(uint8_t physicalQueue)
{
    if (!m_TimelineCreated[physicalQueue])
    {
        m_QueueTimelines[physicalQueue] = m_Device->CreateTimelineSemaphore(0);
        m_TimelineCreated[physicalQueue] = true;
    }
}

void RGFrame::BuildRenderPassDesc(uint32_t attFirst, uint32_t attCount, RenderPassDesc& out) const
{
    out = RenderPassDesc{}; // start from defaults, then set every used slot explicitly
    uint32_t colorCount = 0;
    for (uint32_t i = attFirst; i < attFirst + attCount; ++i)
    {
        const RGAttachmentRec& rec = m_Attachments[i];
        // Structural guard for the Load-consumes-content rule: any future
        // attachment helper that records a Load without the derived read
        // would silently cull producers and lose write visibility.
        assert((rec.Ops.Load != RGLoadOp::Load || m_Graph.HasReadAccess(rec.Pass, rec.Tex)) &&
               "RenderGraph: LoadOp::Load attachment without a declared read on the resource");
        const TextureHandle handle(PhysicalOf(rec.Tex));

        // A sub-range attach (the per-layer cascade contract: one cascade =
        // one array layer) must reach the BACKEND as a custom attachment
        // view — barrier generation already tracks per-cell, but without
        // this the device builds a default whole-resource view and every
        // cascade renders into layer 0.
        const RGResourceDesc& rd = m_Graph.ResourceDesc(rec.Tex);
        const uint32_t resLayers = rd.ArrayLayers > 0 ? rd.ArrayLayers : 1;
        const uint32_t resMips = rd.MipLevels > 0 ? rd.MipLevels : 1;
        const uint32_t baseLayer = rec.Range.BaseLayer;
        const uint32_t layerCount = rec.Range.LayerCount == kRemaining
                                        ? (resLayers - std::min(baseLayer, resLayers))
                                        : rec.Range.LayerCount;
        const uint32_t baseMip = rec.Range.BaseMip;
        const uint32_t mipCount = rec.Range.MipCount == kRemaining
                                      ? (resMips - std::min(baseMip, resMips))
                                      : rec.Range.MipCount;
        const bool subRange = baseLayer != 0 || layerCount != resLayers || baseMip != 0 ||
                              mipCount != resMips;
        TextureViewDesc viewDesc{};
        if (subRange)
        {
            viewDesc.viewType =
                layerCount <= 1 ? TextureViewType::View2D : TextureViewType::View2DArray;
            viewDesc.aspect = rec.IsDepth ? TextureAspect::Depth : TextureAspect::Color;
            viewDesc.baseMip = baseMip;
            viewDesc.levelCount = mipCount;
            viewDesc.baseLayer = baseLayer;
            viewDesc.layerCount = layerCount;
        }

        if (rec.IsDepth)
        {
            out.depthTarget = handle;
            out.depthReadOnly = rec.ReadOnly;
            out.depthLoadOp = ToLoadOp(rec.Ops.Load);
            out.depthStoreOp = ToStoreOp(rec.Ops.Store);
            out.clearDepth = rec.Ops.Load == RGLoadOp::Clear;
            out.clearDepthValue = rec.Ops.Clear.Depth; // reverse-Z: 0.0 = far
            out.clearStencil = false;
            out.stencilLoadOp = RenderPassDesc::LoadOp::DontCare;
            // A read-only attach writes neither aspect: DontCare on the stencil
            // of a combined-format target would be a discard AND an attachment
            // write outside the pass's declared access.
            out.stencilStoreOp = rec.ReadOnly ? RenderPassDesc::StoreOp::None
                                              : RenderPassDesc::StoreOp::DontCare;
            if (subRange)
            {
                out.useDepthView = true;
                out.depthViewDesc = viewDesc;
            }
        }
        else
        {
            const uint32_t s = rec.Slot;
            out.colorTargets[s] = handle;
            out.colorLoadOp[s] = ToLoadOp(rec.Ops.Load);
            out.colorStoreOp[s] = ToStoreOp(rec.Ops.Store);
            out.clearColor[s] = rec.Ops.Load == RGLoadOp::Clear;
            out.clearColorValue[s] = rec.Ops.Clear.Color;
            if (rec.Resolve != kInvalidId)
                out.resolveColorTargets[s] = TextureHandle(PhysicalOf(rec.Resolve));
            if (subRange)
            {
                out.useColorView[s] = true;
                out.colorViewDesc[s] = viewDesc;
            }
            colorCount = colorCount > s + 1 ? colorCount : s + 1;
        }
    }
    out.colorTargetCount = colorCount;
#ifndef NDEBUG
    for (uint32_t s = 0; s < colorCount; ++s)
        assert(out.colorTargets[s].IsValid() && "RenderGraph: color attachment slots must be dense from 0");
#endif
}

void RGFrame::MarkRecordOnWorker(RGPassId p, uint32_t draws)
{
    if (draws < m_MinWorkerPassDraws)
        return;
    if (m_PassRecordsOnWorker.size() <= p)
        m_PassRecordsOnWorker.resize(p + 1, 0);
    m_PassRecordsOnWorker[p] = 1;
}

void RGFrame::MarkIdle(RGPassId p)
{
    if (m_PassIdle.size() <= p)
        m_PassIdle.resize(p + 1, 0);
    m_PassIdle[p] = 1;
}

uint32_t RGFrame::CollectWorkerPasses(const RGSubmission& sub)
{
    m_ScratchWorkerPasses.clear();
    if (!m_RecordParallel || !m_Device->GetCapabilities().supportsPassRecordingOnWorkers)
        return 0;
    // A statistics frame records every pass inline: the pass and scope queries share one
    // record state (m_ScopeRecord), and the scope queries take their indices as they record.
    if (m_ProfilingEnabled && m_PipelineStatisticsEnabled)
        return 0;
    // A pass that records on a worker is a raster pass with attachments.
    if (ToQueueType(sub.PhysicalQueue) != IDevice::QueueType::Graphics)
        return 0;
    const auto& order = m_Graph.ScheduledOrder();
    for (uint32_t si = sub.ScheduledFirst; si < sub.ScheduledFirst + sub.ScheduledCount; ++si)
    {
        const RGPassId p = order[si];
        // An idle pass records only its barriers, inline.
        if (!MayRecordOnWorker(p) || m_ScratchAttRange[p].second == 0 || IsPassIdle(p))
            continue;
        m_ScratchWorkerPasses.push_back({p, ~0u});
    }
    if (m_ScratchWorkerPasses.size() < m_MinWorkerPasses)
        m_ScratchWorkerPasses.clear();
    for (const RGWorkerPass& worker : m_ScratchWorkerPasses)
        m_ScratchRecordsOnWorker[worker.Pass] = 1;
    const uint32_t count = static_cast<uint32_t>(m_ScratchWorkerPasses.size());
    if (m_WorkerRecords.size() < count)
        m_WorkerRecords.resize(count);
    return count;
}

void RGFrame::ReservePassRows(const RGSubmission& sub, IQueryPool* queryPool, bool queueHasTimestamps,
                              CommandList* familyOf)
{
    const auto& order = m_Graph.ScheduledOrder();
    uint32_t worker = 0;
    for (uint32_t si = sub.ScheduledFirst; si < sub.ScheduledFirst + sub.ScheduledCount; ++si)
    {
        const RGPassId p = order[si];
        if (IsPassIdle(p))
            continue; // an idle pass has no profiler row
        const char* name = m_Graph.PassName(p);
        RGPassTiming t;
        CopyRowName(t.Name, name ? name : "RGPass", {});
        t.PassId = p;
        t.Phase = m_Graph.PassPhase(p);
        t.Queue = ToRGQueue(sub.PhysicalQueue);
        t.QueueSupportsTimestamps = queueHasTimestamps;
        // A pass writes its begin and its end timestamp before the next pass begins.
        if (queueHasTimestamps)
        {
            t.BeginQuery = queryPool->ReserveTimestamp(familyOf);
            t.EndQuery = queryPool->ReserveTimestamp(familyOf);
        }
        if (worker < m_ScratchWorkerPasses.size() && m_ScratchWorkerPasses[worker].Pass == p)
            m_ScratchWorkerPasses[worker++].Row = static_cast<uint32_t>(m_ProfilingCurrent.size());
        m_ProfilingCurrent.push_back(t);
    }
}

void RGFrame::NoteAttachmentLayouts(uint32_t attFirst, uint32_t attCount, const RenderPassDesc& desc,
                                    std::vector<ResourceBarrier>& out) const
{
    auto note = [this, &out](RGResourceId texture, uint32_t baseMip, uint32_t baseLayer, uint32_t layerCount)
    {
        ResourceBarrier barrier{};
        barrier.type = ResourceBarrier::Texture;
        barrier.textureHandle = TextureHandle(PhysicalOf(texture));
        barrier.stateAfter = ResourceState::RenderTarget;
        barrier.subresource = {baseMip, 1u, baseLayer, layerCount};
        out.push_back(barrier);
    };
    auto layersOf = [this](RGResourceId texture)
    {
        const uint32_t layers = m_Graph.ResourceDesc(texture).ArrayLayers;
        return layers > 0 ? layers : 1u;
    };
    // BeginRenderPass checks the layouts of the color and resolve attachments only.
    for (uint32_t i = attFirst; i < attFirst + attCount; ++i)
    {
        const RGAttachmentRec& rec = m_Attachments[i];
        if (rec.IsDepth)
            continue;
        const uint32_t s = rec.Slot;
        if (desc.useColorView[s])
            note(rec.Tex, desc.colorViewDesc[s].baseMip, desc.colorViewDesc[s].baseLayer,
                 desc.colorViewDesc[s].layerCount);
        else
            note(rec.Tex, 0u, 0u, layersOf(rec.Tex));
        if (rec.Resolve != kInvalidId)
            note(rec.Resolve, 0u, 0u, layersOf(rec.Resolve));
    }
}

void RGFrame::RecordWorkerPass(uint32_t index, uint8_t physicalQueue, IQueryPool* queryPool)
{
    const RGWorkerPass& worker = m_ScratchWorkerPasses[index];
    RGWorkerRecord& record = m_WorkerRecords[index];
    // Made on the first worker that records it. Begin takes a buffer of the calling thread's pool. The
    // first record of a job thread allocates that thread's pool entry and buffers (AcquireThreadPoolEntry):
    // about 3 requests, once per job thread and device generation.
    if (!record.Commands)
        record.Commands = m_Device->CreateCommandList(ToQueueType(physicalQueue));
    CommandList* cl = record.Commands.get();
    const RGPassId p = worker.Pass;
    const char* name = m_Graph.PassName(p) ? m_Graph.PassName(p) : "RGPass";

    cl->Begin();
    cl->BeginEvent(name);
    SetPassStartMarker(*cl, name);

    const auto attRange = m_ScratchAttRange[p];
    RenderPassDesc rp;
    BuildRenderPassDesc(attRange.first, attRange.second, rp);
    rp.mayDrawIndirectCount = (m_ScratchPassReadsIndirect[p] != 0u);
    // The inline list before this one holds the barriers into the attachment layouts. Note them
    // here, so that BeginRenderPass adds no transition of its own.
    record.AttachmentLayouts.clear();
    NoteAttachmentLayouts(attRange.first, attRange.second, rp, record.AttachmentLayouts);
    cl->RecordStateAfterBarriers(record.AttachmentLayouts);

    RGPassTiming* timing = worker.Row != ~0u ? &m_ProfilingCurrent[worker.Row] : nullptr;
    std::chrono::steady_clock::time_point cpuBegin{};
    if (timing)
    {
        if (queryPool)
            queryPool->WriteReservedTimestamp(cl, timing->BeginQuery);
        cpuBegin = std::chrono::steady_clock::now();
    }

    cl->BeginRenderPass(rp);
    RGContext ctx;
    ctx.m_Frame = this;
    ctx.Cmd = cl;
    ctx.m_Pass = p;
    ctx.m_AttFirst = attRange.first;
    ctx.m_AttCount = attRange.second;
    ctx.m_KeyDirty = true;
    {
        const FramePipelineWork::PassScope passScope(name);
        m_Exec[p].Invoke(m_Exec[p].Fn, ctx);
    }
    cl->EndRenderPass();

    if (timing)
    {
        if (queryPool)
            queryPool->WriteReservedTimestamp(cl, timing->EndQuery);
        timing->CpuMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cpuBegin).count();
    }
    SetPassEndMarker(*cl, name);
    cl->EndEvent();
    cl->End();
}

CommandList* RGFrame::BeginInlineSegment(uint8_t physicalQueue, uint32_t segment, const CommandList& previous)
{
    auto& segments = m_InlineSegments[physicalQueue];
    if (segments.size() < segment)
        segments.resize(segment);
    auto& cl = segments[segment - 1];
    if (!cl)
        cl = m_Device->CreateCommandList(ToQueueType(physicalQueue));
    cl->Begin();
    cl->InheritLayoutRecord(previous);
    return cl.get();
}

void RGFrame::RecordPassBarriers(CommandList& commands)
{
    if (!m_ScratchPassBarriers.empty())
    {
        const auto emitBegin = std::chrono::steady_clock::now();
        commands.BarrierBatch(m_ScratchPassBarriers);
        m_Stats.BarrierEmitMs +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - emitBegin).count();
        ++m_Stats.BarrierBatchesEmitted;
        m_Stats.BarriersEmitted += static_cast<uint32_t>(m_ScratchPassBarriers.size());
    }
    if (!m_ScratchRelocatedBarriers.empty())
        commands.RecordStateAfterBarriers(m_ScratchRelocatedBarriers);
}

void RGFrame::RecordAndSubmit()
{
    const size_t passCount = m_Graph.PassCount();
    const auto& order = m_Graph.ScheduledOrder();

    // A2 STEP-0 record-floor brackets: QueueSubmit and vkCmd*Barrier RECORDING
    // (the barrier COMPUTE is timed separately by GenerateBarriersMs). Neither
    // lands in RGPassTiming::CpuMs — they are the serial floor A2.4 cannot
    // remove. Always-on; a handful of steady_clock pairs per frame.
    using RGClock = std::chrono::steady_clock;
    auto elapsedMs = [](RGClock::time_point begin) {
        return std::chrono::duration<double, std::milli>(RGClock::now() - begin).count();
    };

    // Per-pass attachment ranges (attachments are recorded contiguously per pass
    // during the AddPass setup lambda — single-threaded declaration).
    m_ScratchAttRange.assign(passCount, {0u, 0u});
    for (uint32_t i = 0; i < m_Attachments.size(); ++i)
    {
        auto& r = m_ScratchAttRange[m_Attachments[i].Pass];
        if (r.second == 0)
            r.first = i;
        ++r.second;
    }
    m_ScratchPassReadsIndirect.assign(passCount, 0u);
    for (const RGAccessRecord& a : m_Graph.Accesses())
        if (a.Access == RGAccess::IndirectRead)
            m_ScratchPassReadsIndirect[a.Pass] = 1u;

    // Per pass id: 1 when the pass records on a worker (CollectWorkerPasses fills it per submission).
    m_ScratchRecordsOnWorker.assign(passCount, 0u);
    const bool statisticsOn = m_ProfilingEnabled && m_PipelineStatisticsEnabled;

    // Barrier-batch lookup by scheduled index. The export batch (sentinel
    // ScheduledIndex == pass count) owns no scheduled slot: like every other
    // placed barrier it records at the submission tail the plan derived.
    m_ScratchBatchOfSched.assign(order.size(), nullptr);
    for (const RGBarrierBatch& bb : m_Graph.BarrierBatches())
        if (bb.ScheduledIndex < order.size())
            m_ScratchBatchOfSched[bb.ScheduledIndex] = &bb;
    // Per-barrier derived placement, parallel to Barriers(): kInvalidId records
    // in schedule position, anything else names the submission at whose tail
    // the barrier records — see RGSubmission.cpp steps 2a (cross-physical
    // layout transitions) and 4 (export/normalize sentinels).
    const std::vector<uint32_t>& barrierSubOf = m_Graph.BarrierSubmissions();
    assert(barrierSubOf.size() == m_Graph.Barriers().size() &&
           "RenderGraph: barrier placement out of sync — BuildSubmissionPlan must run first");

    auto translate = [&](const RGBarrier& b, bool crossQueueConsumer, RGQueue consumerQueue,
                         ResourceBarrier& out)
    {
        out = ResourceBarrier{};
        // An ordering proxy stands for untracked buffers, so its barrier is global (RGResourceDesc::OrderingProxy).
        out.type = b.IsTexture                                       ? ResourceBarrier::Texture
                   : m_Graph.ResourceDesc(b.Resource).OrderingProxy ? ResourceBarrier::Memory
                                                                     : ResourceBarrier::Buffer;
        if (b.IsTexture)
            out.textureHandle = TextureHandle(PhysicalOf(b.Resource));
        else
            out.bufferHandle = BufferHandle(PhysicalOf(b.Resource));
        // Depth-format textures sampled as ShaderReadOnly must transition to the
        // depth-read-only layout, not the color one: the descriptor writer binds
        // depth views in DEPTH_STENCIL_READ_ONLY_OPTIMAL (VulkanDevice
        // UpdateDescriptorSet), and a format-blind ShaderResource transition
        // parks the image in SHADER_READ_ONLY_OPTIMAL instead — every draw that
        // samples it then trips VUID-vkCmdDraw-None-09600. DepthSampled maps to
        // exactly the layout the descriptor claims. Applied at record time so
        // the barrier IR (and its unit tests) stays format-blind.
        auto textureState = [&](RGImageLayout layout) -> ResourceState
        {
            ResourceState s = ToResourceState(layout);
            if (s == ResourceState::ShaderResource)
            {
                // The descriptor holds the format.
                const TextureFormat format = static_cast<TextureFormat>(m_Graph.ResourceDesc(b.Resource).Format);
                if (IsDepthFormat(format))
                    s = ResourceState::DepthSampled;
            }
            return s;
        };
        out.stateBefore = b.IsTexture ? textureState(b.OldLayout) : BufferStateFromAccess(b.SrcAccess);
        out.stateAfter = b.IsTexture ? textureState(b.NewLayout) : BufferStateFromAccess(b.DstAccess);
        out.subresource = {b.Range.BaseMip, b.Range.MipCount, b.Range.BaseLayer, b.Range.LayerCount};
        out.rgResourceId = b.Resource;
        // The cell grid is the layout authority for graph-owned textures: the
        // backend must take oldLayout from the compiled stateBefore verbatim.
        out.rgAuthoritativeLayout = b.IsTexture;
        if (crossQueueConsumer)
        {
            // The producing queue's work is ordered by the submission plan's
            // timeline-semaphore wait (which also makes its writes available);
            // the recorded src scope must be valid on THIS queue (pinned rule).
            CrossQueueConsumerSrcScope(consumerQueue, out.srcStageMask, out.srcAccessMask);
        }
        else
        {
            out.srcStageMask = ToEngineStageMask(b.SrcStage);
            out.srcAccessMask = ToEngineAccessMask(b.SrcAccess);
        }
        out.dstStageMask = ToEngineStageMask(b.DstStage);
        out.dstAccessMask = ToEngineAccessMask(b.DstAccess);
    };

    RGContext ctx;
    ctx.m_Frame = this;

    // The cmd-fallback query reset is a frame-level responsibility RenderGraph owns
    // outright once the old graph deletes — the DEVICE writes a _FrameEnd
    // timestamp every presented frame regardless of profiling, and on devices
    // without hostQueryReset this is the only reset. Never gate it on the
    // profiling toggle; record it on the frame's FIRST submission whatever its
    // queue (vkCmdResetQueryPool is valid on compute queues). No-op on
    // hostQueryReset devices. Known inherited edge (same as the old graph): an
    // INDEPENDENT async submission with no timeline edge to the first one is
    // unordered against the reset on fallback devices.
    IQueryPool* resetPool = m_Device ? m_Device->GetQueryPool() : nullptr;
    if (resetPool && !resetPool->IsValid())
        resetPool = nullptr;
    // Profiling brackets gate per submission on each queue family's timestamp support.
    IQueryPool* qp = m_ProfilingEnabled ? resetPool : nullptr;
    m_ProfilingCurrent.clear();
    m_ProfilingScopesCurrent.clear();
    m_ProfilingSegmentsCurrent.clear();
    bool queryResetDone = false;

    const std::vector<RGSubmission>& submissions = m_Graph.Submissions();
    for (uint32_t subIndex = 0; subIndex < submissions.size(); ++subIndex)
    {
        const RGSubmission& sub = submissions[subIndex];
        CommandList* cl = GetOrCreateCommandList(sub.PhysicalQueue);
        cl->Begin();

        if (resetPool && !queryResetDone)
        {
            resetPool->ResetQueries(cl); // outside any render pass, always
            queryResetDone = true;
        }
        const bool subSupportsTimestamps = qp && qp->SupportsTimestamps(cl);

        // The passes of this submission that record on workers record into their own lists
        // before the frame thread records the submission. One QueueSubmit then takes the inline
        // lists and the worker lists in scheduled order, so a destroy during worker recording is
        // tagged with this submission (VulkanDevice deferred destroy).
        const uint32_t workerCount = CollectWorkerPasses(sub);
        const uint32_t firstRow = static_cast<uint32_t>(m_ProfilingCurrent.size());
        if (workerCount > 0)
        {
            if (m_ProfilingEnabled)
                ReservePassRows(sub, qp, subSupportsTimestamps, cl);
            IQueryPool* workerQueries = subSupportsTimestamps ? qp : nullptr;
            const uint8_t physicalQueue = sub.PhysicalQueue;
            m_RecordParallel(workerCount, [this, physicalQueue, workerQueries](uint32_t index)
                             { RecordWorkerPass(index, physicalQueue, workerQueries); });
            m_Stats.WorkerPasses += workerCount;
        }
        m_ScratchSubmitLists.clear();
        uint32_t workerIndex = 0;
        // The next row that ReservePassRows reserved: one for each pass that is not idle, in scheduled order.
        uint32_t reservedRow = firstRow;
        uint32_t segment = 0;
        // cl is the open inline list: null after a worker pass until inline work follows it.
        const CommandList* lastInline = cl;
        auto openInline = [&]()
        {
            if (!cl)
            {
                cl = BeginInlineSegment(sub.PhysicalQueue, ++segment, *lastInline);
                lastInline = cl;
            }
        };

        // §4 lever — submission-front hoist: a FIRST-TOUCH barrier (first-use
        // Undefined init, imported first-touch sync) has no intra-frame
        // producer NOR consumer before it, so all of them batch into ONE call
        // here instead of one batch per producing pass. The flag is generation
        // ground truth — a BottomOfPipe source bit alone is NOT sufficient (a
        // writer after pure reads of an import inherits BottomOfPipe in its
        // source scope yet must stay ordered AFTER those readers).
        m_ScratchHoist.clear();
        for (uint32_t si = sub.ScheduledFirst; si < sub.ScheduledFirst + sub.ScheduledCount; ++si)
        {
            const RGBarrierBatch* bb = m_ScratchBatchOfSched[si];
            if (!bb)
                continue;
            for (uint32_t k = 0; k < bb->Count; ++k)
            {
                const RGBarrier& b = m_Graph.Barriers()[bb->First + k];
                if (!b.FirstTouch)
                    continue;
                // Same physical-property rule as the per-pass path below: a
                // hoisted barrier recorded on a non-source physical queue must
                // have its source scope sanitized to consumer-queue-valid
                // stages (the timeline wait provides the real ordering).
                const bool crossPhysical =
                    b.SrcQueue < kQueueCount &&
                    m_PhysicalQueueOf[b.SrcQueue] != sub.PhysicalQueue;
                ResourceBarrier eb;
                translate(b, crossPhysical, sub.Queue, eb);
                m_ScratchHoist.push_back(eb);
            }
        }
        if (!m_ScratchHoist.empty())
        {
            const auto emitBegin = RGClock::now();
            cl->BarrierBatch(m_ScratchHoist);
            m_Stats.BarrierEmitMs += elapsedMs(emitBegin);
            ++m_Stats.BarrierBatchesEmitted;
            m_Stats.BarriersEmitted += static_cast<uint32_t>(m_ScratchHoist.size());
            m_Stats.BarriersHoisted += static_cast<uint32_t>(m_ScratchHoist.size());
        }

        for (uint32_t si = sub.ScheduledFirst; si < sub.ScheduledFirst + sub.ScheduledCount; ++si)
        {
            const RGPassId p = order[si];
            const char* name = m_Graph.PassName(p);

            // Remaining (non-hoisted) barriers — before BeginRenderPass, always.
            m_ScratchPassBarriers.clear();
            m_ScratchRelocatedBarriers.clear();
            if (const RGBarrierBatch* bb = m_ScratchBatchOfSched[si])
            {
                for (uint32_t k = 0; k < bb->Count; ++k)
                {
                    const RGBarrier& b = m_Graph.Barriers()[bb->First + k];
                    if (b.FirstTouch)
                        continue; // hoisted
                    // Cross-queue is a PHYSICAL property: producer and consumer
                    // on aliased logical queues share one queue's submission
                    // order, there is no semaphore between them, and rewriting
                    // the src scope would DROP the real exec dependency.
                    const bool crossPhysical =
                        b.SrcQueue < kQueueCount &&
                        m_PhysicalQueueOf[b.SrcQueue] != sub.PhysicalQueue;
                    ResourceBarrier eb;
                    translate(b, crossPhysical, sub.Queue, eb);
                    // A transition the plan placed on another submission's tail records
                    // there; this list only notes the layout it leaves.
                    if (barrierSubOf[bb->First + k] != kInvalidId)
                        m_ScratchRelocatedBarriers.push_back(eb);
                    else
                        m_ScratchPassBarriers.push_back(eb);
                }
            }

            if (m_ScratchRecordsOnWorker[p] != 0)
            {
                // The pass's barriers record at the tail of the inline list before its own list.
                if (!m_ScratchPassBarriers.empty() || !m_ScratchRelocatedBarriers.empty())
                {
                    openInline();
                    RecordPassBarriers(*cl);
                }
                if (cl)
                {
                    cl->End();
                    m_ScratchSubmitLists.push_back(cl);
                    cl = nullptr;
                }
                assert(m_ScratchWorkerPasses[workerIndex].Pass == p &&
                       "RenderGraph: worker passes are collected in scheduled order");
                m_ScratchSubmitLists.push_back(m_WorkerRecords[workerIndex].Commands.get());
                ++workerIndex;
                ++reservedRow;
                ++m_Stats.RenderPassesBegun;
                continue;
            }

            openInline();
            // Always called, once per pass: the Metal backend splits its compute encoders here.
            cl->BeginEvent(name ? name : "RGPass");
            SetPassStartMarker(*cl, name ? name : "RGPass");
            RecordPassBarriers(*cl);

            // An idle pass keeps the plan's barriers, which later passes count on, and records nothing else.
            if (IsPassIdle(p))
            {
                assert(!DeclaresEveryPixelWrite(m_Graph, p) && "RenderGraph: an idle pass declares WritesEveryPixel");
                ++m_Stats.IdlePasses;
                SetPassEndMarker(*cl, name ? name : "RGPass");
                cl->EndEvent();
                continue;
            }

            // Profiling bracket: render pass + exec lambda; per-pass barriers
            // and the hoist excluded (matches the old graph's bracket). CPU
            // wall time is independent of GPU timestamps: qp is null on a
            // device without a query pool, and BeginQuery then stays ~0u.
            // Charts still need the CPU rows. A submission with worker passes
            // reserved its rows and timestamps (ReservePassRows).
            std::chrono::steady_clock::time_point cpuBegin{};
            uint32_t passRow = ~0u;
            if (m_ProfilingEnabled)
            {
                if (workerCount > 0)
                {
                    passRow = reservedRow++;
                    if (subSupportsTimestamps)
                        qp->WriteReservedTimestamp(cl, m_ProfilingCurrent[passRow].BeginQuery);
                }
                else
                {
                    RGPassTiming t;
                    CopyRowName(t.Name, name ? name : "RGPass", {});
                    t.PassId = p;
                    t.Phase = m_Graph.PassPhase(p);
                    t.Queue = ToRGQueue(sub.PhysicalQueue);
                    t.QueueSupportsTimestamps = subSupportsTimestamps;
                    if (subSupportsTimestamps)
                        t.BeginQuery = qp->WriteTimestamp(cl, TimestampPoint::SpanBegin);
                    passRow = static_cast<uint32_t>(m_ProfilingCurrent.size());
                    m_ProfilingCurrent.push_back(t);
                }
                cpuBegin = std::chrono::steady_clock::now();
            }

            const auto attRange = m_ScratchAttRange[p];
            bool inRenderPass = false;
            const bool passStatistics = m_ProfilingEnabled && qp && statisticsOn;
            if (attRange.second > 0)
            {
                RenderPassDesc rp;
                BuildRenderPassDesc(attRange.first, attRange.second, rp);
                rp.mayDrawIndirectCount = (m_ScratchPassReadsIndirect[p] != 0u);
                cl->BeginRenderPass(rp);
                inRenderPass = true;
                ++m_Stats.RenderPassesBegun;
            }
            // A pass's query begins and ends inside its render pass: its scopes' queries
            // record there, and Vulkan needs a query to begin and end in the same render pass.
            if (passStatistics)
            {
                BeginPassStatistics(*qp, cl, sub.PhysicalQueue, m_ProfilingCurrent[passRow]);
                if (m_ProfilingCurrent[passRow].StatisticsQuery != ~0u)
                    ArmProfilerScopes(*qp, cl, passRow);
            }

            ctx.Cmd = cl;
            ctx.m_Pass = p;
            ctx.m_AttFirst = attRange.first;
            ctx.m_AttCount = attRange.second;
            ctx.m_KeyDirty = true; // every pass, incl. attachment-less — no stale key leaks
            ctx.m_ProfilerScopesArmed = m_ScopeRecord.Armed;
            {
                const FramePipelineWork::PassScope passScope(name ? name : "RGPass");
                m_Exec[p].Invoke(m_Exec[p].Fn, ctx);
            }
            ctx.m_ProfilerScopesArmed = false;

            if (m_ScopeRecord.Armed)
                FinishProfilerScopes();

            if (inRenderPass)
                cl->EndRenderPass();

            if (m_ProfilingEnabled)
            {
                RGPassTiming& t = m_ProfilingCurrent[passRow];
                if (subSupportsTimestamps)
                {
                    if (workerCount > 0)
                        qp->WriteReservedTimestamp(cl, t.EndQuery);
                    else
                        t.EndQuery = qp->WriteTimestamp(cl, TimestampPoint::SpanEnd);
                }
                t.CpuMs = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - cpuBegin)
                              .count();
            }

            SetPassEndMarker(*cl, name ? name : "RGPass");
            cl->EndEvent();
        }

        // Barriers the plan placed on THIS submission record at its tail —
        // after every pass that touches their resource; foreign accessors are
        // ordered by the plan's derived timeline waits. Two classes arrive
        // here: export/normalize transitions (no pass owns them) and
        // cross-physical layout transitions relocated off their consumer so the
        // producing stage records where it is legal.
        //
        // On the placement's own queue the source scope records verbatim — that
        // is the point of relocating — and a foreign source is sanitized exactly
        // like the per-pass path. A dst scope naming a foreign queue is
        // rewritten the same way, and what carries the discarded visibility
        // differs by class:
        //   · relocated transition — the consumer is a submission in THIS frame
        //     that already waits on this one, and a semaphore signal/wait pair
        //     is a full memory dependency, not merely an execution one;
        //   · export contract — the consumer is next frame. A consumer on the
        //     placement's queue is ordered by submission order; one on another
        //     queue waits on the placement's submission, because the plan records
        //     the export as a write of the physical resource and the next frame's
        //     plan orders conflicting accesses after it (RGCrossFrameAccesses).
        m_ScratchPassBarriers.clear();
        for (uint32_t k = 0; k < barrierSubOf.size(); ++k)
        {
            if (barrierSubOf[k] != subIndex)
                continue;
            const RGBarrier& b = m_Graph.Barriers()[k];
            const bool crossPhysicalSrc =
                b.SrcQueue < kQueueCount && m_PhysicalQueueOf[b.SrcQueue] != sub.PhysicalQueue;
            ResourceBarrier eb;
            translate(b, crossPhysicalSrc, sub.Queue, eb);
            const bool crossPhysicalDst =
                b.DstQueue < kQueueCount && m_PhysicalQueueOf[b.DstQueue] != sub.PhysicalQueue;
            if (crossPhysicalDst)
                CrossQueueConsumerSrcScope(sub.Queue, eb.dstStageMask, eb.dstAccessMask);
            m_ScratchPassBarriers.push_back(eb);
        }
        if (!m_ScratchPassBarriers.empty())
        {
            openInline();
            const auto emitBegin = RGClock::now();
            cl->BarrierBatch(m_ScratchPassBarriers);
            m_Stats.BarrierEmitMs += elapsedMs(emitBegin);
            ++m_Stats.BarrierBatchesEmitted;
            m_Stats.BarriersEmitted += static_cast<uint32_t>(m_ScratchPassBarriers.size());
        }

        if (cl)
        {
            cl->End();
            m_ScratchSubmitLists.push_back(cl);
        }

        EnsureTimeline(sub.PhysicalQueue);
        m_ScratchWaits.clear();
        for (uint32_t wi = 0; wi < sub.WaitCount; ++wi)
        {
            const RGSemaphoreWait& w = sub.Waits[wi];
            EnsureTimeline(static_cast<uint8_t>(w.Queue));
            m_ScratchWaits.push_back({m_QueueTimelines[w.Queue], w.Value});
        }
        m_ScratchSignals.clear();
        m_ScratchSignals.push_back({m_QueueTimelines[sub.PhysicalQueue], sub.SignalValue});

        const auto submitBegin = RGClock::now();
        const bool ok = m_Device->QueueSubmit(ToQueueType(sub.PhysicalQueue), m_ScratchSubmitLists,
                                              m_ScratchWaits, m_ScratchSignals);
        m_Stats.QueueSubmitMs += elapsedMs(submitBegin);
        if (!ok)
        {
            // Q6 mid-frame short-circuit (design F10): a device loss suppresses
            // submits, so stop issuing work against the dead device for the rest
            // of this frame and let the health machine drive recovery. A submit
            // failure on a healthy device is still a bug worth catching (and the
            // GE_DEVICE_RECOVERY=0 lane keeps that assert — health stays Healthy).
            if (m_Device->GetDeviceHealth() != DeviceHealth::Healthy)
            {
                break;
            }
            assert(ok && "RenderGraph: QueueSubmit failed");
        }
        m_LastSignaled[sub.PhysicalQueue] = sub.SignalValue; // WaitForPendingWork target
        ++m_Stats.SubmissionsMade;
    }

    if (m_ProfilingEnabled && !m_ProfilingCurrent.empty())
    {
        // Stash for resolve when this DEVICE frame slot returns (the query
        // pool's latency ring — not the upload ring's). CPU-only rows (no
        // pool) still publish on that slot so Visual Profiler charts fill.
        // swap, not move: the slot's drained vector keeps its capacity.
        const uint32_t fif = m_Device->GetFramesInFlight() > 0 ? m_Device->GetFramesInFlight() : 1u;
        if (m_ProfilingPendingBySlot.size() < fif)
            m_ProfilingPendingBySlot.resize(fif);
        RGProfilingPending& pending = m_ProfilingPendingBySlot[m_Device->GetFrameIndex() % fif];
        std::swap(pending.Passes, m_ProfilingCurrent);
        std::swap(pending.Scopes, m_ProfilingScopesCurrent);
        std::swap(pending.Segments, m_ProfilingSegmentsCurrent);
        std::swap(pending.Skipped, m_ProfilingSkippedCurrent);
        pending.Frame = m_FrameIndex;
        m_ProfilingCurrent.clear();
        m_ProfilingScopesCurrent.clear();
        m_ProfilingSegmentsCurrent.clear();
    }
    m_ProfilingSkippedCurrent.clear();
}

IDevice::GpuSyncToken RGFrame::SubmissionToken(RGQueue queue) const
{
    const uint8_t phys = m_PhysicalQueueOf[static_cast<uint32_t>(queue)];
    if (!m_TimelineCreated[phys] || m_LastSignaled[phys] == 0)
        return {};
    return IDevice::GpuSyncToken{m_QueueTimelines[phys], m_LastSignaled[phys]};
}

void RGFrame::SetProfilingEnabled(bool enabled)
{
#if GE_ENABLE_GPU_PROFILING
    m_ProfilingEnabled = enabled;
#else
    m_ProfilingEnabled = false;
    (void)enabled;
#endif
    if (!m_ProfilingEnabled)
    {
        m_PipelineStatisticsEnabled = false; // the counters ride on the profiled rows
        std::lock_guard lock(m_ProfilingMutex);
        m_ProfilingLatest.clear();
        m_ProfilingScopesLatest.clear();
        m_ProfilingSkippedLatest.clear();
        m_ProfilingSkippedCurrent.clear();
        m_LastResolveStats = RGProfilingResolveStats{};
        for (RGProfilingPending& slot : m_ProfilingPendingBySlot)
        {
            slot.Passes.clear();
            slot.Scopes.clear();
            slot.Segments.clear();
            slot.Skipped.clear();
        }
    }
}

void RGFrame::NoteSkippedPass(const char* name, RGSkippedPassState state)
{
    if (!m_ProfilingEnabled)
        return;
    RGSkippedPass row;
    CopyRowName(row.Name, name ? name : "RGPass", {});
    row.State = state;
    m_ProfilingSkippedCurrent.push_back(row);
}

void RGFrame::SetPipelineStatisticsEnabled(bool enabled)
{
#if GE_ENABLE_GPU_PROFILING
    m_PipelineStatisticsEnabled = enabled;
#else
    m_PipelineStatisticsEnabled = false;
    (void)enabled;
#endif
}

bool RGFrame::PipelineStatisticsSupported() const
{
    IQueryPool* qp = m_Device ? m_Device->GetQueryPool() : nullptr;
    return qp && qp->IsValid() && qp->SupportsPipelineStatistics();
}

void RGFrame::BeginPassStatistics(IQueryPool& queryPool, CommandList* commandList, uint8_t physicalQueue, RGPassTiming& timing)
{
    if (!queryPool.SupportsPipelineStatistics())
    {
        timing.StatisticsState = RGPassStatisticsState::Unsupported;
        return;
    }
    // The pool counts graphics stages, so its queries need a graphics-capable queue.
    if (physicalQueue != m_PhysicalQueueOf[static_cast<uint32_t>(RGQueue::Graphics)])
    {
        timing.StatisticsState = RGPassStatisticsState::NotGraphicsQueue;
        return;
    }
    timing.StatisticsQuery = queryPool.BeginPipelineStats(commandList);
    timing.StatisticsState = timing.StatisticsQuery == ~0u ? RGPassStatisticsState::QueriesUsedUp
                                                      : RGPassStatisticsState::NotReady;
}

void RGContext::SetArmedProfilerScope(const char* scope)
{
    m_Frame->SetProfilerScope(scope, Cmd);
}

void RGFrame::ArmProfilerScopes(IQueryPool& queryPool, CommandList* commandList, uint32_t passRow)
{
    m_ScopeRecord = RGScopeRecordState{};
    m_ScopeRecord.Armed = true;
    m_ScopeRecord.QueryPool = &queryPool;
    m_ScopeRecord.Commands = commandList;
    m_ScopeRecord.PassRow = passRow;
    m_ScopeRecord.SegmentQuery = m_ProfilingCurrent[passRow].StatisticsQuery;
}

void RGFrame::SetProfilerScope(const char* scope, const CommandList* commandList)
{
    // A list recorded on a worker never matches the armed inline command list.
    if (!m_ScopeRecord.Armed || commandList != m_ScopeRecord.Commands)
        return;
    if (scope == m_ScopeRecord.OpenScope ||
        (scope && m_ScopeRecord.OpenScope && std::strcmp(scope, m_ScopeRecord.OpenScope) == 0))
        return;
    assert((!scope || std::strchr(scope, '.') == nullptr) && "RGContext::SetProfilerScope: a scope name has no dot");
    CloseProfilerScope();
    if (!scope)
        return;

    IQueryPool& qp = *m_ScopeRecord.QueryPool;
    CommandList* cl = m_ScopeRecord.Commands;
    if (m_ScopeRecord.SegmentQuery != ~0u)
        qp.EndPipelineStats(cl, m_ScopeRecord.SegmentQuery);
    m_ScopeRecord.SegmentQuery = ~0u;

    RGScopeTiming timing;
    const RGPassTiming& pass = m_ProfilingCurrent[m_ScopeRecord.PassRow];
    CopyRowName(timing.Name, pass.Name, scope);
    timing.PassRow = m_ScopeRecord.PassRow;
    if (qp.SupportsTimestamps(cl))
        timing.BeginQuery = qp.WriteTimestamp(cl, TimestampPoint::SpanBegin);
    timing.StatisticsQuery = qp.BeginPipelineStats(cl);
    timing.StatisticsState =
        timing.StatisticsQuery == ~0u ? RGPassStatisticsState::QueriesUsedUp : RGPassStatisticsState::NotReady;
    m_ProfilingScopesCurrent.push_back(timing);
    m_ScopeRecord.OpenScope = scope;
    m_ScopeRecord.OpenScopeCpuBegin = std::chrono::steady_clock::now();
}

void RGFrame::CloseProfilerScope()
{
    if (!m_ScopeRecord.OpenScope)
        return;
    IQueryPool& qp = *m_ScopeRecord.QueryPool;
    CommandList* cl = m_ScopeRecord.Commands;
    RGScopeTiming& timing = m_ProfilingScopesCurrent.back();
    if (timing.StatisticsQuery != ~0u)
        qp.EndPipelineStats(cl, timing.StatisticsQuery);
    if (qp.SupportsTimestamps(cl))
        timing.EndQuery = qp.WriteTimestamp(cl, TimestampPoint::SpanEnd);
    timing.CpuMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_ScopeRecord.OpenScopeCpuBegin)
            .count();
    m_ScopeRecord.OpenScope = nullptr;
    // The pass's counters continue in a new segment.
    m_ScopeRecord.SegmentQuery = qp.BeginPipelineStats(cl);
    m_ProfilingSegmentsCurrent.push_back({m_ScopeRecord.PassRow, m_ScopeRecord.SegmentQuery});
}

void RGFrame::FinishProfilerScopes()
{
    CloseProfilerScope();
    if (m_ScopeRecord.SegmentQuery != ~0u)
        m_ScopeRecord.QueryPool->EndPipelineStats(m_ScopeRecord.Commands, m_ScopeRecord.SegmentQuery);
    m_ScopeRecord = RGScopeRecordState{};
}

namespace
{
void AddStatistics(PipelineStatistics& total, const PipelineStatistics& part)
{
    total.InputAssemblyVertices += part.InputAssemblyVertices;
    total.InputAssemblyPrimitives += part.InputAssemblyPrimitives;
    total.VertexShaderInvocations += part.VertexShaderInvocations;
    total.ClippingInvocations += part.ClippingInvocations;
    total.ClippingPrimitives += part.ClippingPrimitives;
    total.FragmentShaderInvocations += part.FragmentShaderInvocations;
    total.ComputeShaderInvocations += part.ComputeShaderInvocations;
}

void SubtractStatistics(PipelineStatistics& total, const PipelineStatistics& part)
{
    // The counters are unsigned: a part larger than its total wraps the remainder.
    assert(part.InputAssemblyVertices <= total.InputAssemblyVertices &&
           part.InputAssemblyPrimitives <= total.InputAssemblyPrimitives &&
           part.VertexShaderInvocations <= total.VertexShaderInvocations &&
           part.ClippingInvocations <= total.ClippingInvocations &&
           part.ClippingPrimitives <= total.ClippingPrimitives &&
           part.FragmentShaderInvocations <= total.FragmentShaderInvocations &&
           part.ComputeShaderInvocations <= total.ComputeShaderInvocations &&
           "RenderGraph: the scope rows exceed their pass row");
    total.InputAssemblyVertices -= part.InputAssemblyVertices;
    total.InputAssemblyPrimitives -= part.InputAssemblyPrimitives;
    total.VertexShaderInvocations -= part.VertexShaderInvocations;
    total.ClippingInvocations -= part.ClippingInvocations;
    total.ClippingPrimitives -= part.ClippingPrimitives;
    total.FragmentShaderInvocations -= part.FragmentShaderInvocations;
    total.ComputeShaderInvocations -= part.ComputeShaderInvocations;
}

bool HasCounts(const PipelineStatistics& statistics)
{
    return statistics.InputAssemblyVertices != 0 || statistics.InputAssemblyPrimitives != 0 ||
           statistics.VertexShaderInvocations != 0 || statistics.ClippingInvocations != 0 ||
           statistics.ClippingPrimitives != 0 || statistics.FragmentShaderInvocations != 0 ||
           statistics.ComputeShaderInvocations != 0;
}

// A pass row is Measured only when every part of its counters was measured.
void FoldStatisticsPart(RGFrame::RGPassTiming& pass, RGFrame::RGPassStatisticsState partState,
                        const PipelineStatistics& part)
{
    if (pass.StatisticsState != RGFrame::RGPassStatisticsState::Measured)
        return;
    if (partState != RGFrame::RGPassStatisticsState::Measured)
    {
        pass.StatisticsState = partState;
        return;
    }
    AddStatistics(pass.Statistics, part);
}
} // namespace

void RGFrame::ResolveProfilerScopes(IQueryPool* qp)
{
    RGProfilingPending& pending =
        m_ProfilingPendingBySlot[m_Device->GetFrameIndex() % static_cast<uint32_t>(m_ProfilingPendingBySlot.size())];
    for (const RGStatisticsSegment& segment : pending.Segments)
    {
        PipelineStatistics part;
        const bool measured = qp && segment.Query != ~0u && qp->GetPipelineStatsResult(segment.Query, part);
        const RGPassStatisticsState state = measured ? RGPassStatisticsState::Measured
                                            : segment.Query == ~0u ? RGPassStatisticsState::QueriesUsedUp
                                                                   : RGPassStatisticsState::NotReady;
        FoldStatisticsPart(pending.Passes[segment.PassRow], state, part);
    }
    for (RGScopeTiming& scope : pending.Scopes)
    {
        if (qp && scope.StatisticsQuery != ~0u && qp->GetPipelineStatsResult(scope.StatisticsQuery, scope.Statistics))
            scope.StatisticsState = RGPassStatisticsState::Measured;
        FoldStatisticsPart(pending.Passes[scope.PassRow], scope.StatisticsState, scope.Statistics);
        if (qp && scope.BeginQuery != ~0u && scope.EndQuery != ~0u)
        {
            uint64_t spanTicks = 0;
            if (qp->GetTimestampSpanTicks(scope.BeginQuery, scope.EndQuery, spanTicks))
                scope.GpuSpanMs = qp->TimestampToMs(spanTicks);
        }
    }
    // One row per (pass, scope): the first row of a scope adds the counters and spans of its other ranges.
    size_t kept = 0;
    for (size_t i = 0; i < pending.Scopes.size(); ++i)
    {
        RGScopeTiming& scope = pending.Scopes[i];
        size_t first = kept;
        for (size_t k = 0; k < kept; ++k)
            if (pending.Scopes[k].PassRow == scope.PassRow && std::strcmp(pending.Scopes[k].Name, scope.Name) == 0)
                first = k;
        if (first == kept)
        {
            if (kept != i)
                pending.Scopes[kept] = scope;
            ++kept;
            continue;
        }
        RGScopeTiming& row = pending.Scopes[first];
        row.CpuMs += scope.CpuMs;
        row.GpuSpanMs += scope.GpuSpanMs;
        if (row.StatisticsState == RGPassStatisticsState::Measured)
        {
            if (scope.StatisticsState == RGPassStatisticsState::Measured)
                AddStatistics(row.Statistics, scope.Statistics);
            else
                row.StatisticsState = scope.StatisticsState;
        }
    }
    pending.Scopes.resize(kept);
    AddProfilerRemainderRows(pending);
}

// The counters a pass records outside its scopes go into the row "<pass>.Other", so the scope rows of a
// pass always add up to its pass row. A pass with no scope row or a zero remainder gets no row.
void RGFrame::AddProfilerRemainderRows(RGProfilingPending& pending)
{
    constexpr size_t kNoRow = ~size_t{0};
    size_t passBegin = 0;
    while (passBegin < pending.Scopes.size())
    {
        const uint32_t passRow = pending.Scopes[passBegin].PassRow;
        const RGPassTiming& pass = pending.Passes[passRow];
        // A pass row that is not Measured holds only part of its counters, so it gets no remainder.
        const bool measured = pass.StatisticsState == RGPassStatisticsState::Measured;
        PipelineStatistics remainder = pass.Statistics;
        double scopeSpanMs = 0.0;
        size_t otherRow = kNoRow;
        size_t passEnd = passBegin;
        for (; passEnd < pending.Scopes.size() && pending.Scopes[passEnd].PassRow == passRow; ++passEnd)
        {
            const RGScopeTiming& scope = pending.Scopes[passEnd];
            if (measured)
                SubtractStatistics(remainder, scope.Statistics);
            scopeSpanMs += scope.GpuSpanMs;
            if (std::string_view(scope.Name).ends_with(".Other"))
                otherRow = passEnd;
        }
        // A Measured pass row holds every scope's counters, so the remainder does not go below zero.
        if (!measured || !HasCounts(remainder))
        {
            passBegin = passEnd;
            continue;
        }
        if (otherRow != kNoRow)
        {
            AddStatistics(pending.Scopes[otherRow].Statistics, remainder);
            passBegin = passEnd;
            continue;
        }
        RGScopeTiming other;
        CopyRowName(other.Name, pass.Name, "Other");
        other.PassRow = passRow;
        other.Statistics = remainder;
        other.StatisticsState = RGPassStatisticsState::Measured;
        // The pass span outside the scopes; a scope span includes the cost of its own queries.
        other.GpuSpanMs = std::max(0.0, pass.GpuSpanMs - scopeSpanMs);
        pending.Scopes.insert(pending.Scopes.begin() + static_cast<std::ptrdiff_t>(passEnd), other);
        passBegin = passEnd + 1;
    }
}

RGFrame::RGProfilingSnapshot RGFrame::LastFrameProfiling() const
{
    std::lock_guard lock(m_ProfilingMutex);
    return {m_ProfilingLatest, m_ProfilingScopesLatest, m_ProfilingSkippedLatest, m_LastResolveStats};
}

RGFrame::RGProfilingResolveStats RGFrame::LastResolveStats() const
{
    std::lock_guard lock(m_ProfilingMutex);
    return m_LastResolveStats;
}

TimestampSemantics RGFrame::TimingSemantics() const
{
    IQueryPool* qp = m_Device ? m_Device->GetQueryPool() : nullptr;
    return qp ? qp->GetTimestampSemantics() : TimestampSemantics::PipelinePoint;
}

RGFrame::RGProfilingResolveStats RGFrame::ResolvePassGpuTimestamps(std::vector<RGPassTiming>& pend,
                                                                  IQueryPool* qp)
{
    RGProfilingResolveStats stats;
    const bool havePool = qp && qp->IsValid();
    for (RGPassTiming& t : pend)
    {
        // Read before the timestamp checks below can skip the row.
        if (havePool && t.StatisticsQuery != ~0u && qp->GetPipelineStatsResult(t.StatisticsQuery, t.Statistics))
            t.StatisticsState = RGPassStatisticsState::Measured;
        if (t.BeginQuery == ~0u || t.EndQuery == ~0u)
        {
            // Pool cap exceeded at write time: count only when the pool and this
            // pass's queue family support timestamps.
            if (havePool && t.QueueSupportsTimestamps)
                ++stats.InvalidQueryIndices;
            continue;
        }
        if (!havePool)
            continue;
        QueryResult rBegin, rEnd;
        if (!qp->GetTimestampResult(t.BeginQuery, rBegin) || !rBegin.Available ||
            !qp->GetTimestampResult(t.EndQuery, rEnd) || !rEnd.Available)
        {
            ++stats.ReadFailures; // slot not back yet (caller order contract) — visible, no stall
            continue;
        }
        // After both reads, a refusal counts as non-monotonic.
        uint64_t spanTicks = 0;
        if (!qp->GetTimestampSpanTicks(t.BeginQuery, t.EndQuery, spanTicks))
        {
            ++stats.NonMonotonic;
            continue;
        }
        t.GpuSpanMs = qp->TimestampToMs(spanTicks);
        t.BeginUnit = qp->GetTimestampUnitId(t.BeginQuery);
        t.EndUnit = qp->GetTimestampUnitId(t.EndQuery);
        ++stats.ResolvedPasses;
        // No work-unit range to fold against: the measurement is this pass's own.
        if (t.BeginUnit == IQueryPool::kInvalidTimestampUnit)
        {
            t.SpanCounted = true;
            stats.DistinctSpanGpuMs += t.GpuSpanMs;
        }
    }

    // Fold measurements that are not exclusive to one pass. A pass's span
    // covers the work-unit range [BeginUnit, EndUnit]; overlapping ranges are
    // the same GPU work reported twice (several passes recorded into one
    // encoder, or one pass's encoders sit inside another's range). Widest range
    // first, so a contained span is dropped in favour of the one that spans it.
    // Backends without unit accounting report no ranges and nothing folds.
    m_ScratchSpanOrder.clear();
    for (uint32_t i = 0; i < pend.size(); ++i)
    {
        // A zero span measured no GPU work of its own (both ends landed on one
        // boundary). It is an absence of measurement, not one shared with
        // another pass, so it neither folds nor counts as shared.
        if (pend[i].BeginUnit != IQueryPool::kInvalidTimestampUnit && pend[i].GpuSpanMs > 0.0)
            m_ScratchSpanOrder.push_back(i);
    }
    const auto unitFirst = [&](uint32_t i) { return std::min(pend[i].BeginUnit, pend[i].EndUnit); };
    const auto unitLast = [&](uint32_t i) { return std::max(pend[i].BeginUnit, pend[i].EndUnit); };
    std::stable_sort(m_ScratchSpanOrder.begin(), m_ScratchSpanOrder.end(),
                     [&](uint32_t a, uint32_t b)
                     { return (unitLast(a) - unitFirst(a)) > (unitLast(b) - unitFirst(b)); });
    m_ScratchSpanUnits.clear(); // packed [first, last] ranges already counted
    for (const uint32_t i : m_ScratchSpanOrder)
    {
        const uint32_t first = unitFirst(i);
        const uint32_t last = unitLast(i);
        bool covered = false;
        for (const uint64_t counted : m_ScratchSpanUnits)
        {
            const uint32_t cFirst = static_cast<uint32_t>(counted >> 32);
            const uint32_t cLast = static_cast<uint32_t>(counted & 0xFFFFFFFFu);
            if (first >= cFirst && last <= cLast)
            {
                covered = true;
                break;
            }
        }
        if (covered)
        {
            pend[i].SpanShared = true;
            ++stats.SharedSpanPasses;
            continue;
        }
        m_ScratchSpanUnits.push_back((static_cast<uint64_t>(first) << 32) | last);
        pend[i].SpanCounted = true;
        stats.DistinctSpanGpuMs += pend[i].GpuSpanMs;
    }
    // A span that swallowed another's is shared too — flagged, but counted,
    // since dropping both would lose the measurement entirely.
    for (RGPassTiming& t : pend)
    {
        if (t.SpanShared || t.BeginUnit == IQueryPool::kInvalidTimestampUnit || t.GpuSpanMs <= 0.0)
            continue;
        const uint32_t first = std::min(t.BeginUnit, t.EndUnit);
        const uint32_t last = std::max(t.BeginUnit, t.EndUnit);
        for (const RGPassTiming& other : pend)
        {
            if (&other == &t || other.BeginUnit == IQueryPool::kInvalidTimestampUnit ||
                other.GpuSpanMs <= 0.0)
                continue;
            const uint32_t oFirst = std::min(other.BeginUnit, other.EndUnit);
            const uint32_t oLast = std::max(other.BeginUnit, other.EndUnit);
            if (oFirst <= last && first <= oLast)
            {
                t.SpanShared = true;
                break;
            }
        }
    }
    return stats;
}

void RGFrame::ResolveProfiling()
{
    if (!m_ProfilingEnabled || !m_Device)
        return;
    if (m_ProfilingPendingBySlot.empty())
        return;
    const uint32_t slot = m_Device->GetFrameIndex() % static_cast<uint32_t>(m_ProfilingPendingBySlot.size());
    std::vector<RGPassTiming>& pend = m_ProfilingPendingBySlot[slot].Passes;
    if (pend.empty())
        return;

    IQueryPool* qp = m_Device->GetQueryPool();
    if (qp && !qp->IsValid())
        qp = nullptr;

    RGProfilingResolveStats stats = ResolvePassGpuTimestamps(pend, qp);
    stats.Frame = m_ProfilingPendingBySlot[slot].Frame;
    ResolveProfilerScopes(qp);
    if (qp && !m_LoggedFirstGpuResolve)
    {
        m_LoggedFirstGpuResolve = true;
        Logger::Log::Info("RenderGraph: first GPU timing resolve of {} pending: {} passes resolved, {} read "
                          "failures, {} invalid indices, {} non-monotonic",
                          pend.size(), stats.ResolvedPasses, stats.ReadFailures, stats.InvalidQueryIndices,
                          stats.NonMonotonic);
    }
    {
        std::lock_guard lock(m_ProfilingMutex);
        m_ProfilingLatest = pend; // copy-assign: both vectors retain capacity
        m_ProfilingScopesLatest = m_ProfilingPendingBySlot[slot].Scopes;
        m_ProfilingSkippedLatest = m_ProfilingPendingBySlot[slot].Skipped;
        m_LastResolveStats = stats;
    }
    pend.clear();
    m_ProfilingPendingBySlot[slot].Scopes.clear();
    m_ProfilingPendingBySlot[slot].Segments.clear();
    m_ProfilingPendingBySlot[slot].Skipped.clear();
    // Mandatory: once the slot resets and indices are reused, a stale cache
    // would serve last frame's values for new queries.
    if (qp)
        qp->InvalidateCachedTimestampResults(slot);
}

} // namespace GameEngine::Rendering::RenderGraph
