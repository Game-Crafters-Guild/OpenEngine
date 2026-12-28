// DepthDrawRecorder.cpp
// Implementation of the shared depth-draw executor (design
// s3-depth-executor-2026-07). Relocated verbatim from
// RenderServices::ExecuteDepthOnlyPass; every former RenderServices member
// access is requalified onto the injected DepthDrawServices bundle. Records the
// depth/shadow draws for one already-declared pass into the passed-in RGContext.
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/CascadeShadowCache.h"
#include "Engine/Rendering/ParallaxReliefDepth.h"

#include "Engine/Rendering/CpuDrawStreamBuilder.h"
#include "Engine/Rendering/DepthDrawPlanCache.h"
#include "Engine/Rendering/DrawCommandProducer.h"
#include "Engine/Rendering/DrawStreamLookupKey.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialBinder.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MaterialVertexAnimation.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Engine/Rendering/WorldDrawBuilder.h"
#include "Logger/Logger.h"
#include "Memory/ScratchScope.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineCache.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Geometry/VertexLayoutBuilder.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "StickyGeometryBinder.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory_resource>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

#include "MeshDrawIssuedTally.h"
#include "RenderServicesDetail.h"

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;

void DepthUnderDrawTracker::Mark(uint32_t viewId, uint8_t passType, uint32_t sliceIndex, DepthUnderDrawKind kind)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    DepthUnderDrawKind& marked = m_Marks.GetOrInsert(Key(viewId, passType, sliceIndex));
    marked = std::max(marked, kind);
}

DepthUnderDrawKind DepthUnderDrawTracker::Consume(uint32_t viewId, uint8_t passType, uint32_t sliceIndex)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const uint64_t key = Key(viewId, passType, sliceIndex);
    const DepthUnderDrawKind* marked = m_Marks.Find(key);
    if (marked == nullptr)
        return DepthUnderDrawKind::None;
    const DepthUnderDrawKind kind = *marked;
    m_Marks.Erase(key);
    return kind;
}

DepthUnderDrawKind DepthUnderDrawTracker::Peek(uint32_t viewId, uint8_t passType, uint32_t sliceIndex) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const DepthUnderDrawKind* marked = m_Marks.Find(Key(viewId, passType, sliceIndex));
    return marked == nullptr ? DepthUnderDrawKind::None : *marked;
}

namespace
{

// True when the environment variable `name` starts with 0: a kill switch turns its feature off.
bool EnvironmentFlagOff(const char* name)
{
    const char* value = std::getenv(name);
    return value != nullptr && value[0] == '0';
}
// The stripped depth layout (StrippedDepthVertexFlags) without the skinning
// streams the entry has no buffer for (DepthHeadVertexFlags adds back what a head reads).
Rendering::VertexAttributeFlags EffectiveVertexFlagsForDepthPass(
    const Rendering::MeshGPUEntry&        entry,
    const Rendering::MeshGPUEntryBindings& bindings)
{
    Rendering::VertexAttributeFlags flags = StrippedDepthVertexFlags(entry.vertexFlags);
    if (!bindings.jointsVB.IsValid())
        flags &= ~Rendering::VertexAttributeFlags::HasJoints;
    if (!bindings.weightsVB.IsValid())
        flags &= ~Rendering::VertexAttributeFlags::HasWeights;
    if (!bindings.joints1VB.IsValid())
        flags &= ~Rendering::VertexAttributeFlags::HasJoints1;
    if (!bindings.weights1VB.IsValid())
        flags &= ~Rendering::VertexAttributeFlags::HasWeights1;
    return flags;
}

// A cascade pass marks a slice it did not fully draw; the cascade cache reads the mark at the next declare.
void MarkUnderDraw(const DepthDrawServices& services, const DepthOnlyPassParamsRG& params, DepthUnderDrawKind kind)
{
    const bool cascadePass = params.PassType == DepthPassType::ShadowCascade ||
                             params.PassType == DepthPassType::TransmittanceCascade;
    if (services.UnderDraw != nullptr && cascadePass)
        services.UnderDraw->Mark(static_cast<uint32_t>(params.ViewId), static_cast<uint8_t>(params.PassType),
                                 params.SliceIndex, kind);
}

// What the build and the emit of one depth pass read beside its plan. Counters is null for a witness build: a
// check is not work of the pass.
struct DepthPassInputs
{
    Rendering::RenderGraph::RGContext& Context;
    const DepthDrawServices& Services;
    const DepthOnlyPassParamsRG& Params;
    uint8_t CascadeIndex = Rendering::GPUDrawStreamBuilder::kCascadeIndexNone;
    uint64_t InstanceAddress = 0;
    DepthDrawPlanCache::Counters* Counters = nullptr;
};

void AddCount(const DepthPassInputs& in, std::atomic<uint64_t> DepthDrawPlanCache::Counters::* counter, uint64_t count)
{
    if (in.Counters != nullptr && count != 0u)
        (in.Counters->*counter).fetch_add(count, std::memory_order_relaxed);
}

// Marks an under-draw (MarkUnderDraw) and keeps the plan from being kept, so the pass builds again next frame.
void MarkPlanIncomplete(const DepthPassInputs& in, DepthDrawPlan& plan, DepthUnderDrawKind kind)
{
    MarkUnderDraw(in.Services, in.Params, kind);
    plan.Complete = false;
}

// The skip diagnostic of a batch that the build leaves out.
void LogBuildSkip(const DepthPassInputs& in, const char* reason, const WorldDrawBuilder::BatchKey& key)
{
    const DepthDrawServices& services = in.Services;
    LogMeshDrawSkipDiagnostic("depth", reason, in.Params.ViewId, key.materialIndex, key.meshIndex,
                              services.Streams && services.Streams->IntrospectScatter().PipelineReady, false, 0ull,
                              in.InstanceAddress,
                              services.Device ? services.Device->GetCapabilities().supportsBufferDeviceAddress : false,
                              services.Streams ? services.Streams->GetRangeCount() : 0u);
}

// The batch lookups of one key: appends its packet, or marks why it cannot draw yet. A filtered material draws
// nothing and marks nothing.
void AddBatchPacket(const DepthPassInputs& in, const WorldDrawBuilder::BatchKey& key, const DrawStreamLookupKey& lookup,
                    DepthDrawPlan& plan)
{
    AddCount(in, &DepthDrawPlanCache::Counters::BatchLookups, 1u);
    const DepthDrawServices& services = in.Services;
    const Material* material = key.material;
    if (!material)
    {
        LogBuildSkip(in, "material-null", key);
        MarkPlanIncomplete(in, plan, DepthUnderDrawKind::MissedDraws); // async material publish gap — heals next frames
        return;
    }
    const Rendering::MeshGPUEntry* entry = services.Meshes.Find(key.mesh);
    if (!entry)
    {
        LogBuildSkip(in, "mesh-entry-missing", key);
        MarkPlanIncomplete(in, plan, DepthUnderDrawKind::MissedDraws); // mesh upload in flight — heals next frames
        return;
    }
    Rendering::MeshGPUEntryBindings bindings{};
    const bool drawable = services.Meshes.TryGetDrawableBindings(*entry, bindings);
    if (!drawable || entry->indexCount == 0)
    {
        LogBuildSkip(in, !drawable ? kMeshNotDrawableReason : "index-count-zero", key);
        MarkPlanIncomplete(in, plan, DepthUnderDrawKind::MissedDraws); // buffer not resident yet — heals next frames
        return;
    }
    const DepthPassMaterialFilter filter = FilterDepthPassMaterial(
        in.Params.PassType, material->GetAlphaMode(),
        Rendering::HasKeyword(material->GetVariantKey().materialKeywords, Rendering::MaterialKeyword::Transmission));
    if (filter != DepthPassMaterialFilter::Draws)
    {
        LogBuildSkip(in, filter == DepthPassMaterialFilter::AlphaBlend ? "alpha-blend-filter" : "transmission-depth-filter",
                     key);
        return;
    }

    const EntityDepthHead head = ChooseEntityDepthHead(*material, *entry, bindings, in.Params.PassType,
                                                       kEntityDepthPassKeywords, services.CpuDrawStream != nullptr);
    DepthDrawPacket& packet = plan.Packets.emplace_back();
    packet.BatchMaterial = material;
    packet.MaterialIndex = key.materialIndex;
    packet.MeshIndex = key.meshIndex;
    packet.ClassKey = lookup.classKey;
    packet.MeshKey = lookup.meshKey;
    packet.Bindings = bindings;
    packet.IndexCount = entry->indexCount;
    packet.FirstIndex = entry->firstIndex;
    packet.VertexOffset = static_cast<int32_t>(entry->vertexOffset);
    packet.Topology = entry->topology;
    packet.DepthVertexFlags = head.DepthVertexFlags;
    packet.DrawVertexFlags = head.DrawVertexFlags;
    packet.Head = head.Choice;
    packet.CullMode = material->IsDoubleSided() ? static_cast<Rendering::CullModeFlags>(Rendering::CullModeFlagBits::None)
                                                : services.CullMode;
}

// The key walk of one key list. A light-space pass keys each shared-depth-eligible caster on the sentinel of its
// side: the eligible materials of one (mesh, side) share one range and the shared depth pipeline. A pass with cascade
// None keys on the color class, in step with the color pass (prepass-collapse-2026-07-24).
void WalkKeys(const DepthPassInputs& in, std::span<const WorldDrawBuilder::BatchKey> keys,
              std::pmr::unordered_set<uint64_t>& drawnStreamRanges, DepthDrawPlan& plan)
{
    AddCount(in, &DepthDrawPlanCache::Counters::KeysWalked, keys.size());
    const DepthDrawServices& services = in.Services;
    const std::span<const uint32_t> meshGroups = services.MeshPoolGroups;
    for (const WorldDrawBuilder::BatchKey& key : keys)
    {
        // Cascade None (the camera prepass and the deforming-motion pass) keeps the color class; a light-space
        // pass resolves the depth class.
        const Rendering::MaterialDepthClass depthClass =
            in.CascadeIndex == Rendering::GPUDrawStreamBuilder::kCascadeIndexNone
                ? Rendering::MaterialDepthClass::MaterialDependent
                : services.Materials.GetMaterialDepthClass(key.materialIndex);
        const DrawStreamLookupKey lookup = ResolveDrawStreamLookupKey(key, in.CascadeIndex, depthClass, meshGroups);
        if (!meshGroups.empty() && lookup.meshKey == Rendering::MeshPoolGroupPlan::kAbsentGroup)
        {
            MarkPlanIncomplete(in, plan, DepthUnderDrawKind::MissedDraws); // absent row under a live key — heals next frames
            continue;
        }
        // The first walked key that resolves a GPU range draws it. A guard that skips it keeps the range: a filter
        // skips every key of a range alike, a content guard marks the under-draw. A light-space range can hold the
        // keys of several groups. On the CPU draw stream, each batch has its own instance list: every key draws.
        const uint64_t rangeKey = (static_cast<uint64_t>(lookup.classKey) << 24) | lookup.meshKey;
        if (!services.CpuDrawStream && !drawnStreamRanges.insert(rangeKey).second)
            continue;
        AddBatchPacket(in, key, lookup, plan);
    }
}

// The build of a pass: the key walk and the batch lookups of both key lists into `plan`. `drawnStreamRanges` is the
// walk's empty dedup set, on the caller's innermost scratch scope.
void BuildDepthPlan(const DepthPassInputs& in, const DepthPassKeys& keys, DepthDrawPlan& plan,
                    std::pmr::unordered_set<uint64_t>& drawnStreamRanges)
{
    plan.Clear();
    if (!in.Services.CpuDrawStream)
        drawnStreamRanges.reserve(keys.First.size() + keys.AfterContributors.size());
    plan.FirstHasKeys = !keys.First.empty();
    WalkKeys(in, keys.First, drawnStreamRanges, plan);
    plan.FirstCount = static_cast<uint32_t>(plan.Packets.size());
    plan.AfterHasKeys = !keys.AfterContributors.empty();
    WalkKeys(in, keys.AfterContributors, drawnStreamRanges, plan);
}

// Resolves the depth pipeline (shared or per-material variant) of one segment kind of `packet`. Even segments draw
// with the view's base winding; mirrored (parity-1) segments flip it.
//
// A crossfading TAIL always takes the per-material variant with DepthOnlyFragment | LodCrossfade: the fragment stage
// runs the same GE_LodCrossfadeKeep the colour pass runs, so the depth this writes is exactly the coverage the colour
// pass will keep. The shared depth VS carries no fade code and could not dither, which is why the tail is excluded
// from it here rather than in ChooseDepthHeadPipeline.
DepthPacketPipeline ResolvePacketPipeline(const DepthPassInputs& in, const DepthDrawPacket& packet, bool mirrored,
                                          bool crossfading)
{
    AddCount(in, &DepthDrawPlanCache::Counters::PipelineResolves, 1u);
    const DepthOnlyPassParamsRG& params = in.Params;
    PipelineVariantCache& variants = in.Services.Materials.Variants();
    const Rendering::FrontFace winding =
        mirrored ? Rendering::FlipWinding(in.Services.FrontFace) : in.Services.FrontFace;
    DepthPacketPipeline rd{};
    const DepthSegmentPipelineChoice choice = ChooseDepthSegmentPipeline(
        packet.Head.Keywords, packet.Head.UseSharedDepth, packet.Head.ComposesFragment, crossfading);
    if (choice.UseSharedDepth)
    {
        const auto sharedId = variants.GetSharedDepthPipelineId(packet.DepthVertexFlags, packet.Topology,
                                                                packet.CullMode, params.DepthBiasEnable,
                                                                params.DepthClampEnable, winding);
        if (sharedId.IsValid())
        {
            rd.Pipeline = in.Context.GetOrCreatePipelineVariant(sharedId);
            // The pipeline above took its program from the same layout.
            const SharedDepthForm form = SharedDepthFormOf(packet.DepthVertexFlags);
            rd.Meta = variants.GetSharedDepthShaderMeta(form);
            rd.SetLayouts = variants.GetSharedDepthSetLayouts(form);
            rd.Resolved = rd.Pipeline.IsValid();
            return rd;
        }
    }
    auto [pipeline, unit] = variants.GetOrCompileDepthInstancedVariant(
        *packet.BatchMaterial, packet.DrawVertexFlags, packet.Topology, choice.Keywords, params.RasterizationSamples,
        params.DepthBiasEnable, params.DepthClampEnable, winding, in.Context);
    rd.Pipeline = pipeline;
    if (unit)
    {
        rd.Meta = unit->VariantMeta.get();
        rd.SetLayouts = unit->SetLayouts;
        rd.Resolved = pipeline.IsValid() && unit->MaterialVersion == packet.BatchMaterial->GetVersion();
    }
    // Depth pipelines that compose a fragment stage reflect the material's own sets; the pure-depth ones declare the
    // sets their vertex stage reads (set 0 alone for every mesh material), and the count keeps the binder off the
    // rest.
    rd.SetCount = choice.ComposesFragment
                      ? 0u
                      : std::max<uint32_t>(1u, unit ? static_cast<uint32_t>(unit->SetLayouts.size()) : 1u);
    return rd;
}

// The pipeline of one segment kind of `packet`. The packet keeps a Resolved one: the plan stamp holds the epochs of the
// caches that own the handles, so it lives while its plan is kept. Every other one is resolved again at its next use,
// because its replacement can turn ready inside a frame, where no stamp input moves.
DepthPacketPipeline PacketPipeline(const DepthPassInputs& in, DepthDrawPacket& packet, bool mirrored, bool crossfading)
{
    DepthPacketPipeline& kept = packet.Pipelines[DepthPacketPipelineIndex(mirrored, crossfading)];
    if (!kept.Resolved)
        kept = ResolvePacketPipeline(in, packet, mirrored, crossfading);
    return kept;
}

// The emit of a pass: the binder and the per-pass tallies that each packet's draws add to.
struct DepthPassEmitter
{
    const DepthPassInputs& In;
    MaterialBinder& Binder;
    PassBindingContext& Pass;
    StickyGeometryBinder& Geometry;
    MeshDrawIssuedTally& IssuedDraws;
    Rendering::IndirectSlotStats::Tally& SlotTally;
    uint64_t UploadedCompatListBytes = 0;
    // The draws this pass issued (GE_DRAW_ATTRIBUTION). The GPU stream issues one for each indirect-count segment,
    // the CPU draw stream one for each batch.
    uint32_t DrawsIssued = 0;
};

// Compatibility profile: one direct instanced draw for the batch, from the frame's CPU instance list. A shadow pass
// reads the caster set: without it, an instance that casts no shadow casts here.
void EmitCompatPacket(DepthPassEmitter& emitter, DepthDrawPacket& packet, DepthDrawPlan& plan)
{
    const DepthPassInputs& in = emitter.In;
    const DepthDrawServices& services = in.Services;
    const DepthOnlyPassParamsRG& params = in.Params;
    const bool shadowFamily = params.PassType == DepthPassType::ShadowCascade ||
                              params.PassType == DepthPassType::AreaShadow ||
                              params.PassType == DepthPassType::SpotShadow ||
                              params.PassType == DepthPassType::PointShadow;
    const CpuDrawStreamBuilder::InstanceList instances = services.CpuDrawStream->GetInstances(
        params.ViewId, packet.MaterialIndex, packet.MeshIndex,
        shadowFamily ? CpuDrawStreamBuilder::InstanceSet::ShadowCasters : CpuDrawStreamBuilder::InstanceSet::Camera);
    if (instances.Count == 0u)
        return;
    assert(emitter.UploadedCompatListBytes == services.CpuDrawStream->GetIndexList(params.ViewId).size_bytes() &&
           "the view's instance list was rebuilt after its first pass declared");

    const DepthPacketPipeline rd = PacketPipeline(in, packet, /*mirrored=*/false, /*crossfading=*/false);
    if (!rd.Pipeline.IsValid())
    {
        LogMeshDrawSkipDiagnostic("depth", "depth-pipeline-invalid", params.ViewId, packet.MaterialIndex,
                                  packet.MeshIndex, false, false, 0ull, in.InstanceAddress, false, 0u);
        MarkPlanIncomplete(in, plan, DepthUnderDrawKind::MissedDraws); // async depth-variant publish gate — heals on publish
        return;
    }

    emitter.Geometry.BindMesh(packet.DrawVertexFlags, packet.Bindings);

    // The batch's offset into the view's CompatInstanceList rides the push constant instance_io.glsl's compat branch
    // adds gl_InstanceIndex to; firstInstance stays 0 because it does not reach gl_InstanceIndex through
    // SPIRV-Cross/Metal.
    const uint32_t compatListFirst = instances.First;
    DrawBindings compatBindings{};
    compatBindings.PushConstants =
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(&compatListFirst), sizeof(compatListFirst));

    const auto resolvedPipe = emitter.Binder.BindMaterialForDraw(emitter.Pass, *packet.BatchMaterial,
                                                                 packet.DrawVertexFlags, compatBindings, rd.Pipeline,
                                                                 rd.Meta, rd.SetCount, rd.SetLayouts);
    if (!resolvedPipe.IsValid())
    {
        LogMeshDrawSkipDiagnostic("depth", "material-bind-invalid", params.ViewId, packet.MaterialIndex,
                                  packet.MeshIndex, false, false, 0ull, in.InstanceAddress, false, 0u);
        MarkPlanIncomplete(in, plan, DepthUnderDrawKind::MissedDraws); // bind-time publish gate — heals on publish
        return;
    }

    in.Context.Cmd->DrawIndexed(packet.IndexCount, instances.Count, packet.FirstIndex, packet.VertexOffset,
                                /*firstInstance=*/0u);
    emitter.DrawsIssued += 1u;
    emitter.IssuedDraws.Add(packet.MaterialIndex, packet.MeshIndex, 1u, 0u);
}

// Draws one parity segment of a GPU stream packet with the depth pipeline of its winding and fade state. The mesh's
// index buffer and the push constants are the packet's; only the pipeline and the indirect offsets differ.
void EmitSegment(DepthPassEmitter& emitter, DepthDrawPacket& packet, DepthDrawPlan& plan,
                 const Rendering::GPUDrawStreamBuilder::BatchDrawRange& drawRange, const DrawBindings& drawBindings,
                 bool mirrored, bool crossfading, const Rendering::GPUDrawStreamBuilder::BatchDrawSegment& segment)
{
    const DepthPassInputs& in = emitter.In;
    const DepthDrawServices& services = in.Services;
    const DepthOnlyPassParamsRG& params = in.Params;
    const DepthPacketPipeline rd = PacketPipeline(in, packet, mirrored, crossfading);
    if (!rd.Pipeline.IsValid())
    {
        // Cold dither variant: skip THIS TAIL for the frame and let the async compile heal it. The fading instance is
        // then absent from prepass depth for those frames — exactly the pre-design behaviour, and bounded by the
        // compile — while the colour pass still draws it, so nothing vanishes. Skipping is the only safe option:
        // drawing the tail undithered here would put both levels solidly into depth and z-kill the colour pass's
        // dither.
        LogMeshDrawSkipDiagnostic("depth", "depth-pipeline-invalid", params.ViewId, packet.MaterialIndex,
                                  packet.MeshIndex, true, true, drawRange.indirectionAddress, in.InstanceAddress,
                                  services.Device->GetCapabilities().supportsBufferDeviceAddress,
                                  services.Streams->GetRangeCount());
        MarkPlanIncomplete(in, plan, DepthUnderDrawKind::MissedDraws); // async depth-variant publish gate — heals on publish
        return;
    }
    const auto resolvedPipe = emitter.Binder.BindMaterialForDraw(emitter.Pass, *packet.BatchMaterial,
                                                                 packet.DrawVertexFlags, drawBindings, rd.Pipeline,
                                                                 rd.Meta, rd.SetCount, rd.SetLayouts);
    if (!resolvedPipe.IsValid())
    {
        LogMeshDrawSkipDiagnostic("depth", "material-bind-invalid", params.ViewId, packet.MaterialIndex,
                                  packet.MeshIndex, true, true, drawRange.indirectionAddress, in.InstanceAddress,
                                  services.Device->GetCapabilities().supportsBufferDeviceAddress,
                                  services.Streams->GetRangeCount());
        MarkPlanIncomplete(in, plan, DepthUnderDrawKind::MissedDraws); // bind-time publish gate — heals on publish
        return;
    }
    emitter.IssuedDraws.Add(packet.MaterialIndex, packet.MeshIndex, segment.maxDrawCount,
                            services.Streams->GetRangeCount());
    in.Context.Cmd->DrawIndexedIndirectCount(drawRange.recordBuffer, drawRange.countBuffer,
                                             segment.maxDrawCount, // exact per-batch bound (snapshot capacity)
                                             /*stride=*/5u * sizeof(uint32_t), segment.cmdByteOffset,
                                             segment.countByteOffset);
    ++emitter.DrawsIssued;
    emitter.SlotTally.Add(segment.maxDrawCount);
}

// One GPU stream packet: finds this frame's draw range of the packet and draws its segments. A range that the
// frame's scatter did not publish draws nothing, as on a fresh build.
void EmitStreamPacket(DepthPassEmitter& emitter, DepthDrawPacket& packet, DepthDrawPlan& plan, bool scatterReady)
{
    const DepthPassInputs& in = emitter.In;
    const DepthDrawServices& services = in.Services;
    const DepthOnlyPassParamsRG& params = in.Params;
    if (!scatterReady)
    {
        LogMeshDrawSkipDiagnostic("depth", "drawstream-pipeline-invalid", params.ViewId, packet.MaterialIndex,
                                  packet.MeshIndex, false, false, 0ull, in.InstanceAddress,
                                  services.Device ? services.Device->GetCapabilities().supportsBufferDeviceAddress
                                                  : false,
                                  services.Streams ? services.Streams->GetRangeCount() : 0u);
        MarkPlanIncomplete(in, plan, DepthUnderDrawKind::MissedDraws); // scatter pipeline still compiling — heals next frames
        return;
    }
    const Rendering::GPUDrawStreamBuilder::BatchDrawRange drawRange = services.Streams->FindBatchDrawRange(
        static_cast<uint32_t>(params.ViewId), in.CascadeIndex, packet.ClassKey, packet.MeshKey, params.Phase);
    if (!drawRange.IsValid() || !services.Device)
    {
        LogMeshDrawSkipDiagnostic("depth", !services.Device ? "device-null" : "draw-range-invalid", params.ViewId,
                                  packet.MaterialIndex, packet.MeshIndex, true, drawRange.IsValid(), 0ull,
                                  in.InstanceAddress,
                                  services.Device ? services.Device->GetCapabilities().supportsBufferDeviceAddress
                                                  : false,
                                  services.Streams->GetRangeCount());
        return;
    }
    // The indirection that the range's records index: arena-global firstInstance, one BDA for every batch, slice and
    // cascade of the call that published the range.
    const uint64_t slotIndirectionBda = drawRange.indirectionAddress;
    if (slotIndirectionBda == 0 || in.InstanceAddress == 0)
    {
        LogMeshDrawSkipDiagnostic("depth", slotIndirectionBda == 0 ? "indirection-bda-zero" : "instance-bda-zero",
                                  params.ViewId, packet.MaterialIndex, packet.MeshIndex, true, true,
                                  slotIndirectionBda, in.InstanceAddress,
                                  services.Device->GetCapabilities().supportsBufferDeviceAddress,
                                  services.Streams->GetRangeCount());
        return;
    }

    const ComposedPCInstanced pcInst{slotIndirectionBda, in.InstanceAddress};
    DrawBindings drawBindings{};
    drawBindings.PushConstants =
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(&pcInst), sizeof(pcInst));

    emitter.Geometry.BindMesh(packet.DrawVertexFlags, packet.Bindings);

    // Segments() yields heads and crossfade tails, as the colour pass draws them: a fading instance's tail is its
    // only depth for pre-world consumers, and the shared dither keeps the two levels on disjoint pixels. Only a
    // camera slice has tails (DepthPassDrawsCrossfadeTails); a kept cascade draws one caster class's heads.
    const auto segments =
        params.DrawnCasterClass ? drawRange.ClassSegments(*params.DrawnCasterClass) : drawRange.Segments();
    // A valid range of a slice that splits caster classes has class segments. Without them a kept cascade's pass
    // draws nothing: its slice registration and its declare disagree on the kept cascade.
    assert(!params.DrawnCasterClass || segments.count > 0);
    for (const auto& sd : segments)
    {
        assert(!sd.crossfading || DepthPassDrawsCrossfadeTails(params.PassType));
        EmitSegment(emitter, packet, plan, drawRange, drawBindings, sd.mirrored, sd.crossfading, sd.segment);
    }
}

// Draws the packets [first, end) of `plan`.
void EmitPackets(DepthPassEmitter& emitter, DepthDrawPlan& plan, size_t first, size_t end)
{
    const DepthDrawServices& services = emitter.In.Services;
    const bool scatterReady =
        services.CpuDrawStream || (services.Streams && services.Streams->GetOrCreateScatterPipeline().IsValid());
    for (size_t index = first; index < end; ++index)
    {
        if (services.CpuDrawStream)
            EmitCompatPacket(emitter, plan.Packets[index], plan);
        else
            EmitStreamPacket(emitter, plan.Packets[index], plan, scatterReady);
    }
}

// Every input of a pass's build that its slot does not hold (DepthDrawPlanStamp).
DepthDrawPlanStamp MakePlanStamp(const DepthPassInputs& in, const DepthPassKeys& keys)
{
    const DepthDrawServices& services = in.Services;
    DepthDrawPlanStamp stamp{};
    stamp.FirstSpanRevision = keys.FirstRevision;
    stamp.AfterSpanRevision = keys.AfterContributorsRevision;
    stamp.MaterialDefinitionEpoch = services.Materials.MaterialDefinitionEpoch();
    stamp.DrawnStateGeneration = services.Materials.DrawnStateGeneration();
    stamp.PipelineReadinessEpoch = services.Materials.PipelineReadinessEpoch();
    stamp.VariantCacheEpoch = services.Materials.Variants().GetCacheEpoch();
    if (services.Device)
    {
        const Rendering::PipelineCache& pipelines = services.Device->GetPipelineCache();
        stamp.DevicePipelineCacheEpoch = pipelines.GetCacheEpoch();
        stamp.DevicePipelineInvalidationEpoch = pipelines.GetInvalidationEpoch();
        stamp.DeviceRebuildGeneration = services.Device->GetDeviceRebuildGeneration();
    }
    stamp.MeshContentRevision = services.Meshes.GetContentRevision();
    stamp.MeshResidencyRevision = services.Meshes.GetResidencyRevision();
    stamp.MeshPoolGroupWalks = services.MeshPoolGroupWalks;
    stamp.PassFormats = in.Context.BuildCurrentFormatKey();
    stamp.CullMode = services.CullMode;
    stamp.FrontFace = services.FrontFace;
    stamp.RasterizationSamples = in.Params.RasterizationSamples;
    stamp.DepthBiasEnable = in.Params.DepthBiasEnable;
    stamp.DepthClampEnable = in.Params.DepthClampEnable;
    stamp.CompatShaderProfile = Rendering::IsCompatShaderProfile();
    return stamp;
}

// The first group of stamp inputs that changed between `kept` and `now`.
DepthPlanBuildReason ChangedStampInput(const DepthDrawPlanStamp& kept, const DepthDrawPlanStamp& now)
{
    if (kept.DeviceRebuildGeneration != now.DeviceRebuildGeneration)
        return DepthPlanBuildReason::DeviceRebuild;
    if (kept.FirstSpanRevision != now.FirstSpanRevision || kept.AfterSpanRevision != now.AfterSpanRevision)
        return DepthPlanBuildReason::Spans;
    if (kept.MaterialDefinitionEpoch != now.MaterialDefinitionEpoch ||
        kept.DrawnStateGeneration != now.DrawnStateGeneration)
        return DepthPlanBuildReason::Materials;
    if (kept.PipelineReadinessEpoch != now.PipelineReadinessEpoch)
        return DepthPlanBuildReason::PipelineReadiness;
    if (kept.VariantCacheEpoch != now.VariantCacheEpoch || kept.DevicePipelineCacheEpoch != now.DevicePipelineCacheEpoch ||
        kept.DevicePipelineInvalidationEpoch != now.DevicePipelineInvalidationEpoch)
        return DepthPlanBuildReason::PipelineCaches;
    if (kept.MeshContentRevision != now.MeshContentRevision ||
        kept.MeshResidencyRevision != now.MeshResidencyRevision || kept.MeshPoolGroupWalks != now.MeshPoolGroupWalks)
        return DepthPlanBuildReason::Meshes;
    return DepthPlanBuildReason::PassState;
}

// The name of the first field in which `fresh` differs from `kept`, and the packet of that field; null when the two
// plans are equal. `fresh` resolved the pipelines that `kept` resolved.
const char* FirstPlanDifference(const DepthDrawPlan& kept, const DepthDrawPlan& fresh, size_t& outPacket)
{
    outPacket = 0;
    if (kept.Packets.size() != fresh.Packets.size())
        return "packet count";
    if (kept.FirstCount != fresh.FirstCount || kept.FirstHasKeys != fresh.FirstHasKeys ||
        kept.AfterHasKeys != fresh.AfterHasKeys)
        return "key list split";
    if (kept.Complete != fresh.Complete)
        return "completeness (an under-draw or a pipeline that is not ready)";
    for (size_t index = 0; index < kept.Packets.size(); ++index)
    {
        outPacket = index;
        const DepthDrawPacket& a = kept.Packets[index];
        const DepthDrawPacket& b = fresh.Packets[index];
        if (a.BatchMaterial != b.BatchMaterial || a.MaterialIndex != b.MaterialIndex || a.MeshIndex != b.MeshIndex)
            return "batch";
        if (a.ClassKey != b.ClassKey || a.MeshKey != b.MeshKey)
            return "draw range key";
        if (!(a.Bindings == b.Bindings) || a.IndexCount != b.IndexCount || a.FirstIndex != b.FirstIndex ||
            a.VertexOffset != b.VertexOffset || a.Topology != b.Topology)
            return "mesh geometry";
        if (a.DepthVertexFlags != b.DepthVertexFlags || a.DrawVertexFlags != b.DrawVertexFlags)
            return "vertex layout";
        if (a.Head.Keywords != b.Head.Keywords || a.Head.UseSharedDepth != b.Head.UseSharedDepth ||
            a.Head.ComposesFragment != b.Head.ComposesFragment || a.CullMode != b.CullMode)
            return "depth head";
        for (size_t pipeline = 0; pipeline < DepthDrawPacket::kPipelineCount; ++pipeline)
        {
            if (a.Pipelines[pipeline].Resolved && !(a.Pipelines[pipeline] == b.Pipelines[pipeline]))
                return "pipeline";
        }
    }
    return nullptr;
}

#ifndef NDEBUG
// The DebugFast witness of a reused plan: builds the plan again as on a miss and compares it with the kept one, field
// by field. A difference is an input that the stamp does not hold: it asserts with the pass, the packet and the
// field. The fresh plan then replaces the kept one.
void WitnessKeptPlan(const DepthPassInputs& in, const DepthPassKeys& keys, DepthDrawPlanSlot& slot)
{
    const DepthPassInputs check{in.Context, in.Services, in.Params, in.CascadeIndex, in.InstanceAddress, nullptr};
    Memory::ScratchScope scratch;
    DepthDrawPlan fresh(&scratch.Resource());
    std::pmr::unordered_set<uint64_t> drawnStreamRanges{&scratch.Resource()};
    BuildDepthPlan(check, keys, fresh, drawnStreamRanges);
    for (size_t index = 0; index < std::min(fresh.Packets.size(), slot.Plan.Packets.size()); ++index)
    {
        for (size_t pipeline = 0; pipeline < DepthDrawPacket::kPipelineCount; ++pipeline)
        {
            if (slot.Plan.Packets[index].Pipelines[pipeline].Resolved)
                fresh.Packets[index].Pipelines[pipeline] =
                    ResolvePacketPipeline(check, fresh.Packets[index], (pipeline & 1u) != 0u, (pipeline & 2u) != 0u);
        }
    }
    size_t packet = 0;
    if (const char* field = FirstPlanDifference(slot.Plan, fresh, packet))
    {
        const DepthOnlyPassParamsRG& params = in.Params;
        Logger::Log::Error("[DepthDrawPlan] the kept plan of pass {} (view {}, slice {}, phase {}, caster class {}) "
                           "differs from a fresh build at packet {} in its {}: the build reads an input that the plan "
                           "stamp does not hold. Add that input to DepthDrawPlanStamp (MakePlanStamp in "
                           "DepthDrawRecorder.cpp)",
                           DepthPassTag(params.PassType), static_cast<uint32_t>(params.ViewId), params.SliceIndex,
                           static_cast<uint32_t>(params.Phase),
                           params.DrawnCasterClass ? static_cast<int>(*params.DrawnCasterClass) : -1, packet, field);
        // The assert ends the process: the queued line reaches the sinks first.
        Logger::Log::Flush();
        assert(false && "DepthDrawPlan: a kept plan differs from a fresh build (see the error log)");
    }
    slot.Plan.Packets.assign(fresh.Packets.begin(), fresh.Packets.end());
    slot.Plan.FirstCount = fresh.FirstCount;
    slot.Plan.FirstHasKeys = fresh.FirstHasKeys;
    slot.Plan.AfterHasKeys = fresh.AfterHasKeys;
    slot.Plan.Complete = fresh.Complete;
}
#endif

// The plan that the pass emits. A pass with a slot on the GPU-driven path emits its kept plan while the stamp holds,
// else builds into the slot; every other pass builds into `scratchPlan`. Sets `outKeeping` for a slot that keeps the
// plan when the emit leaves it complete. `scratchPlan` and `drawnStreamRanges` are on the innermost scratch scope.
DepthDrawPlan& PreparePlan(const DepthPassInputs& in, const DepthPassKeys& keys, DepthDrawPlan& scratchPlan,
                           std::pmr::unordered_set<uint64_t>& drawnStreamRanges, DepthDrawPlanSlot*& outKeeping)
{
    outKeeping = nullptr;
    DepthDrawPlanSlot* slot = in.Params.PlanSlot;
    DepthDrawPlanCache* cache = in.Services.Plans;
    if (!slot || !cache || in.Services.CpuDrawStream)
    {
        AddCount(in, &DepthDrawPlanCache::Counters::Builds, 1u);
        BuildDepthPlan(in, keys, scratchPlan, drawnStreamRanges);
        return scratchPlan;
    }
    slot->Witness.Advance();
    const DepthDrawPlanStamp stamp = MakePlanStamp(in, keys);
    if (slot->Kept && slot->Stamp == stamp)
    {
        AddCount(in, &DepthDrawPlanCache::Counters::Reuses, 1u);
#ifndef NDEBUG
        if (slot->Witness.TakeWitness(cache->WitnessEveryFrame()))
        {
            AddCount(in, &DepthDrawPlanCache::Counters::Witnesses, 1u);
            WitnessKeptPlan(in, keys, *slot);
        }
#endif
        outKeeping = slot;
        return slot->Plan;
    }
    const DepthPlanBuildReason reason = slot->Kept ? ChangedStampInput(slot->Stamp, stamp)
                                        : slot->Built ? DepthPlanBuildReason::Incomplete
                                                      : DepthPlanBuildReason::NewSlot;
    AddCount(in, &DepthDrawPlanCache::Counters::Builds, 1u);
    if (in.Counters)
        in.Counters->BuildsByReason[static_cast<size_t>(reason)].fetch_add(1u, std::memory_order_relaxed);
    BuildDepthPlan(in, keys, slot->Plan, drawnStreamRanges);
    slot->Stamp = stamp;
    slot->Kept = false;
    slot->Built = true;
    outKeeping = slot;
    return slot->Plan;
}

} // namespace

bool PrepassHeadRunsFragmentStage(const Material& material)
{
    return ChooseDepthHeadPipeline(kEntityDepthPassKeywords, DepthPassType::Prepass,
                                   material.GetAlphaMode() == MaterialAlphaMode::Mask,
                                   /*runsVertexModifier=*/false, /*sharedDepthOffered=*/false,
                                   WritesReliefDepth(material.GetVariantKey().materialKeywords),
                                   /*shadesAlongRay=*/false)
        .ComposesFragment;
}

bool CasterHeadRunsFragmentStage(const Material& material)
{
    const Rendering::MaterialKeyword materialKeywords = material.GetVariantKey().materialKeywords;
    return ChooseDepthHeadPipeline(kEntityDepthPassKeywords, DepthPassType::ShadowCascade,
                                   material.GetAlphaMode() == MaterialAlphaMode::Mask,
                                   /*runsVertexModifier=*/false, /*sharedDepthOffered=*/false,
                                   WritesReliefDepth(materialKeywords),
                                   Rendering::HasKeyword(materialKeywords,
                                                         Rendering::MaterialKeyword::SurfaceShadesAlongRay))
        .ComposesFragment;
}

DepthPassKeys DepthPassKeysOf(const WorldDrawBuilder& builder, Rendering::ViewId viewId, DepthPassType passType,
                              bool cpuDrawStream)
{
    using KeySpan = WorldDrawBuilder::KeySpan;
    const auto spans = [&builder, viewId](KeySpan first, std::optional<KeySpan> after)
    {
        DepthPassKeys keys{builder.GetBatchKeys(viewId, first), {}, builder.GetSpanRevision(viewId, first), 0u};
        if (after)
        {
            keys.AfterContributors = builder.GetBatchKeys(viewId, *after);
            keys.AfterContributorsRevision = builder.GetSpanRevision(viewId, *after);
        }
        return keys;
    };
    switch (passType)
    {
    case DepthPassType::Prepass:
        return spans(KeySpan::OccluderDepth, KeySpan::FragmentDepth);
    case DepthPassType::ShadowCascade:
    case DepthPassType::AreaShadow:
    case DepthPassType::SpotShadow:
    case DepthPassType::PointShadow:
        // A shadow pass writes only depth, so its order changes no result: the early depth test then rejects a
        // cutout fragment behind an opaque caster before its alpha test runs.
        return spans(KeySpan::CasterDepth, KeySpan::CasterFragmentDepth);
    case DepthPassType::TransmittanceCascade:
        return cpuDrawStream ? DepthPassKeys{builder.GetBatchKeys(viewId), {}} : spans(KeySpan::TintCaster, {});
    case DepthPassType::DeformationMotion:
        return spans(KeySpan::Deforming, {});
    case DepthPassType::Count:
        break;
    }
    return {};
}

std::span<const DrawCommand> ContributorDepthCommands(
    const ViewRegistry& views, Rendering::ViewId viewId, DepthPassType passType,
    Rendering::GPUDrawStreamBuilder::SlicePhase phase,
    std::optional<Rendering::GPUDrawStreamBuilder::CasterClass> drawnCasterClass)
{
    if (phase != Rendering::GPUDrawStreamBuilder::SlicePhase::A ||
        drawnCasterClass == Rendering::GPUDrawStreamBuilder::CasterClass::Static)
        return {};
    const auto* pv = views.FindPerView(viewId);
    if (!pv)
        return {};
    const auto& cmds = pv->DepthCommands[static_cast<size_t>(passType)];
    return {cmds.data(), cmds.size()};
}

std::span<const DrawCommand> NonOccludingPrepassHeads(const ViewRegistry& views, Rendering::ViewId viewId)
{
    const auto* pv = views.FindPerView(viewId);
    if (!pv)
        return {};
    return {pv->NonOccludingPrepassHeads.data(), pv->NonOccludingPrepassHeads.size()};
}

// Prepass shared-depth collapse (prepass-collapse-2026-07-24): eligible
// camera-prepass draws bind the shared position-only depth PSO instead of the
// per-material full-fat variant. The kill switch restores the pre-change
// selection exactly for triage; the draw set and ranges are identical either
// way.
bool PrepassSharedDepthEnabled()
{
    static const bool kEnabled = !EnvironmentFlagOff("GE_PREPASS_SHARED_DEPTH");
    return kEnabled;
}

bool DepthPassOffersSharedDepth(DepthPassType passType, bool cpuDrawStream)
{
    // Every depth layout has a shared form that blends it as its colour pass does (SharedDepthFormOf), eight
    // influences included. A form whose .spv is missing falls back to the per-material variant at the pipeline
    // lookup (ResolvePacketPipeline).
    // shadow_depth_shared.vert is precompiled SPIR-V with GE_INSTANCED and buffer_reference baked in: there is no
    // compat variant of it, so under the compat profile every depth draw takes the composed per-material variant.
    return !cpuDrawStream &&
           (passType == DepthPassType::ShadowCascade || passType == DepthPassType::AreaShadow ||
            passType == DepthPassType::SpotShadow || passType == DepthPassType::PointShadow ||
            (passType == DepthPassType::Prepass && PrepassSharedDepthEnabled()));
}

EntityDepthHead ChooseEntityDepthHead(const Material& material, const Rendering::MeshGPUEntry& entry,
                                      const Rendering::MeshGPUEntryBindings& bindings, DepthPassType passType,
                                      Rendering::MaterialKeyword passKeywords, bool cpuDrawStream)
{
    EntityDepthHead out{};
    out.DepthVertexFlags = EffectiveVertexFlagsForDepthPass(entry, bindings);
    // The color pass re-tests the prepass depth (nearer-or-equal, or Equal for a Mask head), so both need
    // bit-exact clip positions: one camera_relative.glsl chain and invariant gl_Position. Metal keeps invariance
    // only with MakeMetalCompileOptions at run time and MetalLibraryCompileFlags in a shipped library.

    const bool sharedDepthOffered = DepthPassOffersSharedDepth(passType, cpuDrawStream);
    const bool vertexModified = MaterialHasVertexModifier(material);
    const Rendering::MaterialKeyword materialKeywords = material.GetVariantKey().materialKeywords;
    out.Choice = ChooseDepthHeadPipeline(
        passKeywords, passType, material.GetAlphaMode() == MaterialAlphaMode::Mask,
        DepthPassRunsVertexModifier(passType, vertexModified, MaterialDeformsVertices(material)), sharedDepthOffered,
        WritesReliefDepth(materialKeywords),
        Rendering::HasKeyword(materialKeywords, Rendering::MaterialKeyword::SurfaceShadesAlongRay));
    out.DrawVertexFlags = DepthHeadVertexFlags(
        out.DepthVertexFlags, Rendering::BoundStreamVertexFlags(entry, bindings, material.IgnoresVertexColor()),
        vertexModified, DepthPassReadsVertexColor(passType, material.GetAlphaMode()), out.Choice.Keywords);
    return out;
}

// Asked at declaration, before the prepass records. A built pipeline leaves the device's cache only by
// ClearConcreteOnly (device rebuild) or an LRU that nothing sizes.
bool PrepassDrawsMaskHead(const Material& material, const Rendering::MeshGPUEntry& entry,
                          const Rendering::MeshGPUEntryBindings& bindings,
                          const Rendering::PipelineFormatKey& prepassFormats, Rendering::FrontFace winding,
                          PipelineVariantCache& variants)
{
    const EntityDepthHead head = ChooseEntityDepthHead(material, entry, bindings, DepthPassType::Prepass,
                                                       kEntityDepthPassKeywords, /*cpuDrawStream=*/false);
    if (head.Choice.UseSharedDepth)
        return false;
    const PipelineVariantCache::VariantServeUnit* unit = variants.FindOrRequestPrepassVariant(
        material, head.DrawVertexFlags, entry.topology, head.Choice.Keywords, winding);
    return unit != nullptr && variants.EnsureConcreteWarm(material, unit->PipelineId, prepassFormats);
}

std::optional<Rendering::PipelineFormatKey> CameraPrepassFormatKey(Rendering::TextureFormat depthFormat,
                                                                   uint32_t sampleCount)
{
    if (depthFormat == Rendering::TextureFormat{})
        return std::nullopt;
    const Rendering::RenderGraph::RGAttachmentKeyInput attachment{0u, /*IsDepth=*/true, depthFormat, sampleCount};
    return Rendering::RenderGraph::DeriveFormatKey(&attachment, 1u, Rendering::TextureFormat{});
}

uint64_t MaskHeadId(uint32_t materialIndex, uint32_t meshIndex)
{
    return (static_cast<uint64_t>(materialIndex) << 32) | meshIndex;
}

std::span<const uint64_t> MaskHeadsTestingPrepassCoverage(std::span<const WorldDrawBuilder::BatchKey> keys,
                                                          ReliefDepthSource source,
                                                          const Rendering::MeshGPURegistry& meshes,
                                                          PipelineVariantCache& variants,
                                                          const Rendering::PipelineFormatKey& prepassFormats,
                                                          Rendering::FrontFace winding, std::span<uint64_t> heads)
{
    assert(heads.size() >= keys.size());
    size_t count = 0;
    for (const WorldDrawBuilder::BatchKey& key : keys)
    {
        const Material* material = key.material;
        if (!material ||
            !ColorTestsPrepassCoverage(material->GetVariantKey().materialKeywords, material->GetAlphaMode(), source,
                                       material->GetDepthTestOverride().value_or(true)))
            continue;
        const Rendering::MeshGPUEntry* entry = meshes.Find(key.mesh);
        Rendering::MeshGPUEntryBindings bindings{};
        if (entry && meshes.TryGetDrawableBindings(*entry, bindings) &&
            PrepassDrawsMaskHead(*material, *entry, bindings, prepassFormats, winding, variants))
            heads[count++] = MaskHeadId(key.materialIndex, key.meshIndex);
    }
    const std::span<uint64_t> written = heads.first(count);
    std::sort(written.begin(), written.end());
    return written;
}

bool ParallaxDepthOffsetEnabled()
{
    static const bool kEnabled = !EnvironmentFlagOff("GE_PARALLAX_DEPTH_OFFSET");
    return kEnabled;
}

namespace
{
// The non-occluding prepass draws its forward heads alone: the entity batches are in the camera prepass already.
bool DrawsNonOccludingHeadsAlone(const DepthOnlyPassParamsRG& params)
{
    return params.PassType == DepthPassType::Prepass &&
           params.Phase == Rendering::GPUDrawStreamBuilder::SlicePhase::A && params.Heads == PrepassHeads::NonOccluding;
}

// The cull stream slice that the pass draws. The tint pass reads the streams of the depth cascade, which hold the glass
// too. kCascadeIndexNone is the main view (the camera prepass and the deforming-motion pass).
uint8_t DepthPassCascadeIndex(const DepthOnlyPassParamsRG& params)
{
    switch (params.PassType)
    {
    case DepthPassType::ShadowCascade:
    case DepthPassType::TransmittanceCascade:
        return static_cast<uint8_t>(params.SliceIndex);
    case DepthPassType::AreaShadow:
        return kAreaShadowCullingIndex;
    case DepthPassType::SpotShadow:
        return kSpotShadowCullingIndex;
    case DepthPassType::PointShadow:
        return PointShadowCullingIndex(params.SliceIndex);
    case DepthPassType::Prepass:
    case DepthPassType::DeformationMotion:
    case DepthPassType::Count:
        break;
    }
    return Rendering::GPUDrawStreamBuilder::kCascadeIndexNone;
}

// Walk-skip: true when the previous frame's GPU cull left no caster in the opaque shadow slice of the pass, which then
// keeps the layer that it cleared. Contributor commands and an unknown count force the walk.
// GE_SHADOW_WALK_EARLYOUT=0 turns the skip off.
bool SkipsSliceWithoutCasters(const DepthDrawServices& services, const DepthOnlyPassParamsRG& params,
                              uint8_t cascadeIndex, std::span<const DrawCommand> contributors)
{
    static const bool kShadowWalkEarlyOut = !EnvironmentFlagOff("GE_SHADOW_WALK_EARLYOUT");
    const bool isOpaqueShadowSlice =
        params.PassType == DepthPassType::ShadowCascade || params.PassType == DepthPassType::AreaShadow ||
        params.PassType == DepthPassType::SpotShadow || params.PassType == DepthPassType::PointShadow;
    // The survivor stat is produced by the GPU scatter; the compat profile never
    // runs it, so an unguarded early-out would skip every shadow slice forever.
    return kShadowWalkEarlyOut && !services.CpuDrawStream && isOpaqueShadowSlice && contributors.empty() &&
           services.Streams &&
           services.Streams->PreviousFrameShadowSurvivors(static_cast<uint32_t>(params.ViewId), cascadeIndex,
                                                          params.Phase) == 0u;
}
} // namespace

uint32_t DepthPassDrawCount(const DepthOnlyPassParamsRG& params, const DepthDrawServices& services)
{
    if (DrawsNonOccludingHeadsAlone(params))
        return static_cast<uint32_t>(NonOccludingPrepassHeads(services.Views, params.ViewId).size());
    const auto contributors = ContributorDepthCommands(services.Views, params.ViewId, params.PassType, params.Phase,
                                                       params.DrawnCasterClass);
    if (SkipsSliceWithoutCasters(services, params, DepthPassCascadeIndex(params), contributors))
        return 0u;
    if (const DepthDrawPlanSlot* slot = params.PlanSlot; slot && slot->Built)
        return static_cast<uint32_t>(slot->Plan.Packets.size() + contributors.size());
    const DepthPassKeys keys =
        DepthPassKeysOf(services.DrawBuilder, params.ViewId, params.PassType, services.CpuDrawStream != nullptr);
    return static_cast<uint32_t>(keys.First.size() + keys.AfterContributors.size() + contributors.size());
}

void RecordDepthOnlyPass(Rendering::RenderGraph::RGContext& c,
                         DepthOnlyPassParamsRG params,
                         const DepthDrawServices& services)
{
    auto* cmd = c.Cmd;
    if (!cmd)
        return;

    if (params.ViewportWidth != 0 && params.ViewportHeight != 0)
    {
        cmd->SetViewport(static_cast<float>(params.ViewportX),
                         static_cast<float>(params.ViewportY),
                         static_cast<float>(params.ViewportWidth),
                         static_cast<float>(params.ViewportHeight));
        cmd->SetScissor(params.ViewportX, params.ViewportY,
                        params.ViewportWidth, params.ViewportHeight);
    }

    // The key lists of the non-occluding prepass stay empty, so every entity path below is skipped.
    const bool nonOccludingPrepass = DrawsNonOccludingHeadsAlone(params);
    const DepthPassKeys entityKeys =
        nonOccludingPrepass
            ? DepthPassKeys{}
            : DepthPassKeysOf(services.DrawBuilder, params.ViewId, params.PassType, services.CpuDrawStream != nullptr);
    const size_t entityKeyCount = entityKeys.First.size() + entityKeys.AfterContributors.size();

    const auto* passView = services.Views.FindPerView(params.ViewId);
    // Every entity head draws through the instanced fetch, whatever the view's world pass recorded this frame.
    const MaterialKeyword passKeywords = kEntityDepthPassKeywords;

    const uint32_t passInstanceIndex = DepthPassInstanceIndex(params);
    // Contributor draws (CBT terrain in the camera prepass, terrain grass in the non-occluding
    // prepass, registered depth producers in the light-space passes) carry their own pinned
    // depth pipelines.
    const auto depthCommands =
        nonOccludingPrepass ? NonOccludingPrepassHeads(services.Views, params.ViewId)
                            : ContributorDepthCommands(services.Views, params.ViewId, params.PassType, params.Phase,
                                                       params.DrawnCasterClass);
    // The camera prepass also draws the non-occluding heads when no non-occluding prepass was
    // declared for the view (a pipeline without DepthResolve, or a resolve that did not run).
    const auto fallbackHeads =
        (params.PassType == DepthPassType::Prepass && !nonOccludingPrepass &&
         params.Phase == Rendering::GPUDrawStreamBuilder::SlicePhase::A && passView != nullptr &&
         !passView->NonOccludingPrepassDeclared)
            ? NonOccludingPrepassHeads(services.Views, params.ViewId)
            : std::span<const DrawCommand>{};
    LogMeshPassDiagnostic(
        "depth", "pass-enter", params.ViewId,
        entityKeyCount, depthCommands.size(),
        services.Streams ? services.Streams->GetRangeCount() : 0u);

    const bool runEntityDraws = entityKeyCount != 0u;
    const bool hasAnyDraws = runEntityDraws || !depthCommands.empty() || !fallbackHeads.empty();
    if (!hasAnyDraws)
    {
        LogMeshPassDiagnostic(
            "depth", "pass-no-draws", params.ViewId,
            entityKeyCount, depthCommands.size(),
            services.Streams ? services.Streams->GetRangeCount() : 0u);
        return;
    }

    const uint8_t cascadeIdx = DepthPassCascadeIndex(params);
    if (SkipsSliceWithoutCasters(services, params, cascadeIdx, depthCommands))
    {
        LogMeshPassDiagnostic("depth", "walk-skip-empty-slice", params.ViewId,
                              entityKeyCount, depthCommands.size(),
                              services.Streams->GetRangeCount());
        // The count is the previous frame's: a caster that entered since is
        // not drawn. The cascade cache re-renders an EmptySlice slot until
        // its inputs are still, then keeps the cleared layer.
        MarkUnderDraw(services, params, DepthUnderDrawKind::EmptySlice);
        return;
    }

    Rendering::GPUScene* gpuScene = services.Scene;
    const uint64_t instanceAddress =
        (services.Device && gpuScene && gpuScene->GetInstanceBuffer().IsValid())
            ? services.Device->GetBufferDeviceAddress(gpuScene->GetInstanceBuffer())
            : 0ull;
    const DepthPassInputs inputs{c, services, params, cascadeIdx, instanceAddress,
                                 services.Plans ? &services.Plans->GetCounters() : nullptr};

    // The resolved table arrives pre-built (Cam + contributor overrides were
    // patched at declaration) — no post-BeginPass upserts in this arm.
    auto& binder = services.Materials.Binder();
    const uint64_t uploadedCompatListBytes = UploadedCompatInstanceListBytes(params.Resources);
    auto pass = binder.BeginPass(*cmd, params.ViewId, c, passKeywords,
                                 std::move(params.Resources), passInstanceIndex);

    // The entity draws this pass issued, added to the recent mesh-draw diagnostics at scope exit.
    MeshDrawIssuedTally issuedDraws("depth", params.ViewId);
    // The command slots this pass's indirect-count draws reserve, added to the app frame at scope exit.
    Rendering::IndirectSlotStats::Tally slotTally(services.Streams ? &services.Streams->IndirectSlots() : nullptr,
                                                  DepthPassTag(params.PassType), static_cast<uint32_t>(params.ViewId),
                                                  cascadeIdx, static_cast<uint8_t>(params.Phase));
    StickyGeometryBinder geometryBinder(*cmd);
    DepthPassEmitter emitter{inputs, binder, pass, geometryBinder, issuedDraws, slotTally, uploadedCompatListBytes};

    // A pass with a kept plan walks no key and looks up no batch while its stamp holds (PreparePlan). The plan of a
    // pass without a slot and the walk's dedup set take their memory from this scope: once the thread's scratch arena
    // is warm, they make no heap request.
    Memory::ScratchScope scratch;
    DepthDrawPlan scratchPlan(&scratch.Resource());
    std::pmr::unordered_set<uint64_t> drawnStreamRanges{&scratch.Resource()};
    DepthDrawPlanSlot* keeping = nullptr;
    DepthDrawPlan& plan = PreparePlan(inputs, entityKeys, scratchPlan, drawnStreamRanges, keeping);

    auto recordContributorDraw = [&](const DrawCommand& dc)
    {
        Rendering::PipelineHandle resolvedPipe{};
        if (dc.InternedPipeline.IsValid())
            resolvedPipe = c.GetOrCreatePipelineVariant(dc.InternedPipeline);
        if (!resolvedPipe.IsValid())
            return;

        geometryBinder.BindVertexBuffer(dc.Geometry.AltGeom.VB, Rendering::VertexBinding::Core);
        geometryBinder.BindIndexBuffer(dc.Geometry.AltGeom.IB, dc.Geometry.AltGeom.IndexType);

        Rendering::PipelineHandle bound{};
        if (dc.Material)
        {
            bound = binder.BindMaterialForDraw(
                pass, *dc.Material, dc.VertexFlags, dc.Bindings,
                resolvedPipe, dc.PipelineMeta, dc.PipelineSetCount, /*setLayouts=*/{});
        }
        else if (dc.PipelineMeta)
        {
            bound = binder.BindPipelineForDraw(
                pass, resolvedPipe, *dc.PipelineMeta, dc.Bindings,
                dc.PipelineSetCount, /*setLayouts=*/{});
        }
        if (!bound.IsValid())
            return;

        if (dc.UseIndirect && dc.IndirectCommandBuffer.IsValid())
        {
            cmd->DrawIndexedIndirectCount(
                dc.IndirectCommandBuffer,
                dc.IndirectCountBuffer,
                dc.IndirectMaxDrawCount,
                dc.IndirectStride,
                dc.IndirectCommandOffset,
                dc.IndirectCountOffset);
            slotTally.Add(dc.IndirectMaxDrawCount);
        }
        else if (dc.SubDraws.empty())
        {
            cmd->DrawIndexed(dc.IndexCount, dc.InstanceCount,
                              dc.FirstIndex, dc.VertexOffset, dc.FirstInstance);
        }
        else
        {
            for (const auto& sub : dc.SubDraws)
            {
                cmd->DrawIndexed(sub.IndexCount, sub.InstanceCount,
                                  sub.FirstIndex, sub.VertexOffset, sub.FirstInstance);
            }
        }
    };

    const DrawProducerRegistry::ScopeNameTable& producerNames = DrawProducerRegistry::ScopeNames();
    auto recordContributorDraws = [&](std::span<const DrawCommand> commands)
    {
        for (const auto& dc : commands)
        {
            c.SetProfilerScope(producerNames[dc.Producer].data());
            recordContributorDraw(dc);
        }
    };
    // The camera prepass records its heads with a fragment stage after its occluders and contributors (the
    // terrain), so the early depth test rejects a cutout fragment behind them before its alpha test runs. The
    // prepass writes only depth, so the order does not change the result.
    if (plan.FirstHasKeys)
        c.SetProfilerScope(producerNames[DrawProducerRegistry::kInstances].data());
    EmitPackets(emitter, plan, 0u, plan.FirstCount);
    recordContributorDraws(depthCommands);
    if (plan.AfterHasKeys)
        c.SetProfilerScope(producerNames[DrawProducerRegistry::kInstances].data());
    EmitPackets(emitter, plan, plan.FirstCount, plan.Packets.size());
    recordContributorDraws(fallbackHeads);
    c.SetProfilerScope(nullptr);
    // A plan is kept only when it drew every batch it names: a pass that marked an under-draw builds again.
    if (keeping)
        keeping->Kept = plan.Complete;

    if (DrawAttributionEnabled())
    {
        LogDrawAttribution(DepthPassTag(params.PassType), params.ViewId, entityKeyCount, emitter.DrawsIssued,
                           pass.PipelineBinds, pass.DescriptorBinds,
                           0u /* group census logged by the color pass */);
    }

    binder.EndPass(pass);
}

} // namespace Engine::Renderer
} // namespace GameEngine
