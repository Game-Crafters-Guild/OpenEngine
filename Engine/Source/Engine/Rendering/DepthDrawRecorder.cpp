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
#include "Memory/ScratchScope.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Geometry/VertexLayoutBuilder.h"
#include "StickyGeometryBinder.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory_resource>
#include <span>
#include <unordered_set>
#include <utility>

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

} // namespace

std::span<const DrawCommand> ContributorDepthCommands(const ViewRegistry& views, Rendering::ViewId viewId,
                                                      DepthPassType passType,
                                                      Rendering::GPUDrawStreamBuilder::SlicePhase phase)
{
    if (passType == DepthPassType::DeformationMotion || phase != Rendering::GPUDrawStreamBuilder::SlicePhase::A)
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

bool DepthPassOffersSharedDepth(DepthPassType passType, Rendering::VertexAttributeFlags depthVertexFlags,
                                bool cpuDrawStream)
{
    // SKINNED_8 keeps the per-material prepass variant: the shared skinned VS blends only 4 of its 8 influences.
    const bool isSkinned8Depth = Rendering::HasFlag(depthVertexFlags, Rendering::VertexAttributeFlags::HasJoints1) ||
                                 Rendering::HasFlag(depthVertexFlags, Rendering::VertexAttributeFlags::HasWeights1);
    // shadow_depth_shared.vert is precompiled SPIR-V with GE_INSTANCED and buffer_reference baked in: there is no
    // compat variant of it, so under the compat profile every depth draw takes the composed per-material variant.
    return !cpuDrawStream &&
           (passType == DepthPassType::ShadowCascade || passType == DepthPassType::AreaShadow ||
            passType == DepthPassType::SpotShadow || passType == DepthPassType::PointShadow ||
            (passType == DepthPassType::Prepass && PrepassSharedDepthEnabled() && !isSkinned8Depth));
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

    const bool sharedDepthOffered = DepthPassOffersSharedDepth(passType, out.DepthVertexFlags, cpuDrawStream);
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
// PipelineCache::Clear or InvalidateByTags (asset hot reload), ClearConcreteOnly (device rebuild) or an LRU
// that nothing sizes.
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

FlatSet<uint64_t> MaskHeadsTestingPrepassCoverage(std::span<const WorldDrawBuilder::BatchKey> keys,
                                                  ReliefDepthSource source, const Rendering::MeshGPURegistry& meshes,
                                                  PipelineVariantCache& variants,
                                                  const Rendering::PipelineFormatKey& prepassFormats,
                                                  Rendering::FrontFace winding)
{
    FlatSet<uint64_t> heads;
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
            heads.Insert(MaskHeadId(key.materialIndex, key.meshIndex));
    }
    return heads;
}

bool ParallaxDepthOffsetEnabled()
{
    static const bool kEnabled = !EnvironmentFlagOff("GE_PARALLAX_DEPTH_OFFSET");
    return kEnabled;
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

    // The deforming-motion producer draws one subset of the same keys: the
    // materials whose vertex modifier the composed motion variant can evaluate
    // at two endpoints. Every other pass type draws the view's whole set.
    const bool motionPass = params.PassType == DepthPassType::DeformationMotion;
    // The non-occluding prepass draws its forward heads alone: the entity batches are in the camera
    // prepass already, so the key list stays empty and every entity path below is skipped.
    const bool nonOccludingPrepass = params.PassType == DepthPassType::Prepass &&
                                     params.Phase == Rendering::GPUDrawStreamBuilder::SlicePhase::A &&
                                     params.Heads == PrepassHeads::NonOccluding;
    std::span<const WorldDrawBuilder::BatchKey> entityKeys =
        nonOccludingPrepass ? std::span<const WorldDrawBuilder::BatchKey>{}
        : motionPass        ? services.DrawBuilder.GetDeformingBatchKeys(params.ViewId)
                            : services.DrawBuilder.GetBatchKeys(params.ViewId);

    const auto* passView = services.Views.FindPerView(params.ViewId);
    // Every entity head draws through the instanced fetch, whatever the view's world pass recorded this frame.
    const MaterialKeyword passKeywords = kEntityDepthPassKeywords;

    const uint32_t passInstanceIndex = DepthPassInstanceIndex(params);
    // Contributor draws (CBT terrain in the camera prepass, terrain grass in the non-occluding
    // prepass, registered depth producers in the light-space passes) carry their own pinned
    // depth pipelines.
    const auto depthCommands =
        nonOccludingPrepass ? NonOccludingPrepassHeads(services.Views, params.ViewId)
                            : ContributorDepthCommands(services.Views, params.ViewId, params.PassType, params.Phase);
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
        entityKeys.size(), depthCommands.size(),
        services.Streams ? services.Streams->GetRangeCount() : 0u);

    const bool runEntityDraws = !entityKeys.empty();
    const bool hasAnyDraws = runEntityDraws || !depthCommands.empty() || !fallbackHeads.empty();
    if (!hasAnyDraws)
    {
        LogMeshPassDiagnostic(
            "depth", "pass-no-draws", params.ViewId,
            entityKeys.size(), depthCommands.size(),
            services.Streams ? services.Streams->GetRangeCount() : 0u);
        return;
    }

    // Per-slice cull stream identity (constant across every key of this pass).
    // TransmittanceCascade reuses the SAME per-cascade cull streams as the
    // depth cascade (glass was culled into them already), so it shares the
    // cascade slot. kCascadeIndexNone == main-view / depth-prepass slice.
    uint8_t cascadeIdx = Rendering::GPUDrawStreamBuilder::kCascadeIndexNone;
    if (params.PassType == DepthPassType::ShadowCascade ||
        params.PassType == DepthPassType::TransmittanceCascade)
        cascadeIdx = static_cast<uint8_t>(params.SliceIndex);
    else if (params.PassType == DepthPassType::AreaShadow)
        cascadeIdx = kAreaShadowCullingIndex;
    else if (params.PassType == DepthPassType::SpotShadow)
        cascadeIdx = kSpotShadowCullingIndex;
    else if (params.PassType == DepthPassType::PointShadow)
        cascadeIdx = PointShadowCullingIndex(params.SliceIndex);

    // Walk-skip: when the previous frame's GPU cull left no caster in an opaque shadow slice, keep the layer
    // the pass cleared and skip the draw walk. Contributor commands and an unknown count force the walk.
    // GE_SHADOW_WALK_EARLYOUT=0 turns the skip off.
    static const bool kShadowWalkEarlyOut = !EnvironmentFlagOff("GE_SHADOW_WALK_EARLYOUT");
    const bool isOpaqueShadowSlice =
        params.PassType == DepthPassType::ShadowCascade ||
        params.PassType == DepthPassType::AreaShadow ||
        params.PassType == DepthPassType::SpotShadow ||
        params.PassType == DepthPassType::PointShadow;
    // The survivor stat is produced by the GPU scatter; the compat profile never
    // runs it, so an unguarded early-out would skip every shadow slice forever.
    if (kShadowWalkEarlyOut && !services.CpuDrawStream && isOpaqueShadowSlice
        && depthCommands.empty() && services.Streams)
    {
        const uint32_t survivors = services.Streams->PreviousFrameShadowSurvivors(
            static_cast<uint32_t>(params.ViewId), cascadeIdx, params.Phase);
        if (survivors == 0u)
        {
            LogMeshPassDiagnostic("depth", "walk-skip-empty-slice", params.ViewId,
                                  entityKeys.size(), depthCommands.size(),
                                  services.Streams->GetRangeCount());
            // The count is the previous frame's: a caster that entered since is
            // not drawn. The cascade cache re-renders an EmptySlice slot until
            // its inputs are still, then keeps the cleared layer.
            MarkUnderDraw(services, params, DepthUnderDrawKind::EmptySlice);
            return;
        }
    }

    Rendering::GPUScene* gpuScene = services.Scene;
    const auto& meshRegistry = services.Meshes;

    const uint64_t kInstGpuInstancesAddr =
        (services.Device && gpuScene && gpuScene->GetInstanceBuffer().IsValid())
            ? services.Device->GetBufferDeviceAddress(gpuScene->GetInstanceBuffer())
            : 0ull;

    // The resolved table arrives pre-built (Cam + contributor overrides were
    // patched at declaration) — no post-BeginPass upserts in this arm.
    auto& binder = services.Materials.Binder();
    [[maybe_unused]] const uint64_t uploadedCompatListBytes =
        UploadedCompatInstanceListBytes(params.Resources);
    auto pass = binder.BeginPass(*cmd, params.ViewId, c, passKeywords,
                                 std::move(params.Resources), passInstanceIndex);

    ComposedPCInstanced pcInst{};

    // GE_DRAW_ATTRIBUTION: the draws this pass issued. The GPU stream issues one for each indirect-count segment, the
    // CPU draw stream one for each batch.
    uint32_t attribDrawsIssued = 0;
    // The command slots this pass's indirect-count draws reserve, added to the app frame at scope exit.
    Rendering::IndirectSlotStats::Tally slotTally(services.Streams ? &services.Streams->IndirectSlots() : nullptr,
                                                  DepthPassTag(params.PassType), static_cast<uint32_t>(params.ViewId),
                                                  cascadeIdx, static_cast<uint8_t>(params.Phase));

    // A filled span keys the GPU ranges on the pool group; an empty span keys them on the mesh.
    // The walk draws each GPU range one time. On the CPU draw stream, each batch draws its own instance list.
    const std::span<const uint32_t> meshGroups = services.MeshPoolGroups;
    // The walk's dedup set takes its memory from this scope: once the thread's
    // scratch arena is warm, it makes no heap request.
    Memory::ScratchScope scratch;
    std::pmr::unordered_set<uint64_t> drawnStreamRanges{&scratch.Resource()};
    if (!services.CpuDrawStream)
        drawnStreamRanges.reserve(entityKeys.size());

    StickyGeometryBinder geometryBinder(*cmd);

    // `lookup` arrives resolved by the walk, so the walk-level range dedup and
    // the range lookup here key on the SAME axes by construction.
    auto recordEntityBatch = [&](const WorldDrawBuilder::BatchKey& key,
                                 const DrawStreamLookupKey& lookup)
    {
        const Material* material = key.material;
        if (!material)
        {
            LogMeshDrawSkipDiagnostic(
                "depth", "material-null", params.ViewId,
                key.materialIndex, key.meshIndex,
                services.Streams && services.Streams->GetOrCreateScatterPipeline().IsValid(),
                false, 0ull, kInstGpuInstancesAddr,
                services.Device ? services.Device->GetCapabilities().supportsBufferDeviceAddress : false,
                services.Streams ? services.Streams->GetRangeCount() : 0u);
            MarkUnderDraw(services, params, DepthUnderDrawKind::MissedDraws); // async material publish gap — heals next frames
            return;
        }
        const auto* entry = meshRegistry.Find(key.mesh);
        if (!entry)
        {
            LogMeshDrawSkipDiagnostic(
                "depth", "mesh-entry-missing", params.ViewId,
                key.materialIndex, key.meshIndex,
                services.Streams && services.Streams->GetOrCreateScatterPipeline().IsValid(),
                false, 0ull, kInstGpuInstancesAddr,
                services.Device ? services.Device->GetCapabilities().supportsBufferDeviceAddress : false,
                services.Streams ? services.Streams->GetRangeCount() : 0u);
            MarkUnderDraw(services, params, DepthUnderDrawKind::MissedDraws); // mesh upload in flight — heals next frames
            return;
        }
        Rendering::MeshGPUEntryBindings entryBindings{};
        const bool drawable = meshRegistry.TryGetDrawableBindings(*entry, entryBindings);
        if (!drawable || entry->indexCount == 0)
        {
            LogMeshDrawSkipDiagnostic(
                "depth", !drawable ? kMeshNotDrawableReason : "index-count-zero",
                params.ViewId, key.materialIndex, key.meshIndex,
                services.Streams && services.Streams->GetOrCreateScatterPipeline().IsValid(),
                false, 0ull, kInstGpuInstancesAddr,
                services.Device ? services.Device->GetCapabilities().supportsBufferDeviceAddress : false,
                services.Streams ? services.Streams->GetRangeCount() : 0u);
            MarkUnderDraw(services, params, DepthUnderDrawKind::MissedDraws); // buffer not resident yet — heals next frames
            return;
        }
        const DepthPassMaterialFilter filter = FilterDepthPassMaterial(
            params.PassType, material->GetAlphaMode(),
            Rendering::HasKeyword(material->GetVariantKey().materialKeywords,
                                  Rendering::MaterialKeyword::Transmission));
        if (filter != DepthPassMaterialFilter::Draws)
        {
            LogMeshDrawSkipDiagnostic(
                "depth",
                filter == DepthPassMaterialFilter::AlphaBlend ? "alpha-blend-filter"
                                                              : "transmission-depth-filter",
                params.ViewId, key.materialIndex, key.meshIndex,
                services.Streams && services.Streams->GetOrCreateScatterPipeline().IsValid(),
                false, 0ull, kInstGpuInstancesAddr,
                services.Device ? services.Device->GetCapabilities().supportsBufferDeviceAddress : false,
                services.Streams ? services.Streams->GetRangeCount() : 0u);
            return;
        }

        const EntityDepthHead depthHead = ChooseEntityDepthHead(*material, *entry, entryBindings, params.PassType,
                                                                passKeywords, services.CpuDrawStream != nullptr);
        const Rendering::VertexAttributeFlags depthVertexFlags = depthHead.DepthVertexFlags;
        const DepthSegmentPipelineChoice& head = depthHead.Choice;
        const Rendering::VertexAttributeFlags drawVertexFlags = depthHead.DrawVertexFlags;
        const Rendering::CullModeFlags depthCullMode = material->IsDoubleSided()
            ? static_cast<Rendering::CullModeFlags>(Rendering::CullModeFlagBits::None)
            : services.CullMode;
        const bool isSkinnedDepth = Rendering::HasFlag(
            depthVertexFlags,
            Rendering::VertexAttributeFlags::HasJoints
            | Rendering::VertexAttributeFlags::HasWeights);

        // Resolve the depth pipeline (shared or per-material variant) for one
        // winding and fade state. Even segments draw with the view base;
        // mirrored (parity-1) segments flip it. Compiled lazily per segment that
        // actually draws, so mirror-free scenes never compile the flipped
        // winding and a settled frame never compiles the dither variant.
        //
        // A crossfading TAIL always takes the per-material variant with
        // DepthOnlyFragment | LodCrossfade: the fragment stage runs the same
        // GE_LodCrossfadeKeep the colour pass runs, so the depth this writes is
        // exactly the coverage the colour pass will keep. The shared depth VS
        // carries no fade code and could not dither, which is why the tail is
        // excluded from it here rather than in ChooseDepthHeadPipeline.
        struct ResolvedDepthPipeline
        {
            PipelineHandle pipeline{};
            const Rendering::ShaderMeta* meta = nullptr;
            std::span<const Rendering::DescriptorSetLayoutId> setLayouts;
            // 0 = derive the count from the variant meta (a fragment stage
            // brings the material's own sets); otherwise the vertex-only
            // pipeline's own set count.
            uint32_t setCount = 1u;
        };
        auto resolveDepthPipeline = [&](Rendering::FrontFace winding,
                                        bool crossfading) -> ResolvedDepthPipeline
        {
            ResolvedDepthPipeline rd{};
            const DepthSegmentPipelineChoice choice = ChooseDepthSegmentPipeline(
                head.Keywords, head.UseSharedDepth, head.ComposesFragment, crossfading);
            if (choice.UseSharedDepth)
            {
                const auto sharedId = services.Materials.Variants().GetSharedDepthPipelineId(
                    depthVertexFlags, entry->topology, depthCullMode, params.DepthBiasEnable,
                    params.DepthClampEnable, winding);
                if (sharedId.IsValid())
                {
                    rd.pipeline   = c.GetOrCreatePipelineVariant(sharedId);
                    rd.meta       = services.Materials.Variants().GetSharedDepthShaderMeta(isSkinnedDepth);
                    rd.setLayouts = services.Materials.Variants().GetSharedDepthSetLayouts(isSkinnedDepth);
                    return rd;
                }
            }
            auto [p, e] = services.Materials.Variants().GetOrCompileDepthInstancedVariant(
                *material, drawVertexFlags, entry->topology, choice.Keywords,
                params.RasterizationSamples, params.DepthBiasEnable, params.DepthClampEnable,
                winding, c);
            rd.pipeline = p;
            if (e) { rd.meta = e->VariantMeta.get(); rd.setLayouts = e->SetLayouts; }
            // Depth pipelines that compose a fragment stage reflect the
            // material's own sets; the pure-depth ones declare the sets their
            // vertex stage reads (set 0 alone for every mesh material), and the
            // count keeps the binder off the rest.
            rd.setCount = choice.ComposesFragment
                              ? 0u
                              : std::max<uint32_t>(1u, e ? static_cast<uint32_t>(e->SetLayouts.size()) : 1u);
            return rd;
        };

        // Compatibility profile: one direct instanced draw for each batch, from the frame's CPU instance list. A shadow
        // pass reads the caster set: without it, an instance that casts no shadow casts here.
        if (services.CpuDrawStream)
        {
            const bool shadowFamily = params.PassType == DepthPassType::ShadowCascade
                                   || params.PassType == DepthPassType::AreaShadow
                                   || params.PassType == DepthPassType::SpotShadow
                                   || params.PassType == DepthPassType::PointShadow;
            const CpuDrawStreamBuilder::InstanceList instances =
                services.CpuDrawStream->GetInstances(
                    params.ViewId, key.materialIndex, key.meshIndex,
                    shadowFamily ? CpuDrawStreamBuilder::InstanceSet::ShadowCasters
                                 : CpuDrawStreamBuilder::InstanceSet::Camera);
            if (instances.Count == 0u)
                return;
            assert(uploadedCompatListBytes ==
                       services.CpuDrawStream->GetIndexList(params.ViewId).size_bytes() &&
                   "the view's instance list was rebuilt after its first pass declared");

            const ResolvedDepthPipeline rd = resolveDepthPipeline(services.FrontFace,
                                                                  /*crossfading=*/false);
            if (!rd.pipeline.IsValid())
            {
                LogMeshDrawSkipDiagnostic(
                    "depth", "depth-pipeline-invalid", params.ViewId,
                    key.materialIndex, key.meshIndex, false, false, 0ull,
                    kInstGpuInstancesAddr, false, 0u);
                MarkUnderDraw(services, params, DepthUnderDrawKind::MissedDraws); // async depth-variant publish gate — heals on publish
                return;
            }

            geometryBinder.BindMesh(drawVertexFlags, entryBindings);

            // The batch's offset into the view's CompatInstanceList rides the
            // push constant instance_io.glsl's compat branch adds
            // gl_InstanceIndex to; firstInstance stays 0 because it does not
            // reach gl_InstanceIndex through SPIRV-Cross/Metal.
            const uint32_t compatListFirst = instances.First;
            Engine::Renderer::DrawBindings compatBindings{};
            compatBindings.PushConstants = std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(&compatListFirst),
                sizeof(compatListFirst));

            const auto resolvedPipe = binder.BindMaterialForDraw(
                pass, *material, drawVertexFlags, compatBindings, rd.pipeline,
                rd.meta, rd.setCount, rd.setLayouts);
            if (!resolvedPipe.IsValid())
            {
                LogMeshDrawSkipDiagnostic(
                    "depth", "material-bind-invalid", params.ViewId,
                    key.materialIndex, key.meshIndex, false, false, 0ull,
                    kInstGpuInstancesAddr, false, 0u);
                MarkUnderDraw(services, params, DepthUnderDrawKind::MissedDraws); // bind-time publish gate — heals on publish
                return;
            }

            cmd->DrawIndexed(entry->indexCount, instances.Count, entry->firstIndex,
                             static_cast<int32_t>(entry->vertexOffset),
                             /*firstInstance=*/0u);
            attribDrawsIssued += 1u;
            PushMeshDrawIssuedDiagnostic("depth", params.ViewId, key.materialIndex,
                                         key.meshIndex, 1u, 0u);
            return;
        }

        if (!services.Streams || !services.Streams->GetOrCreateScatterPipeline().IsValid())
        {
            LogMeshDrawSkipDiagnostic(
                "depth", "drawstream-pipeline-invalid", params.ViewId,
                key.materialIndex, key.meshIndex,
                false, false, 0ull, kInstGpuInstancesAddr,
                services.Device ? services.Device->GetCapabilities().supportsBufferDeviceAddress : false,
                services.Streams ? services.Streams->GetRangeCount() : 0u);
            MarkUnderDraw(services, params, DepthUnderDrawKind::MissedDraws); // scatter pipeline still compiling — heals next frames
            return;
        }
        const Rendering::GPUDrawStreamBuilder::BatchDrawRange drawRange =
            services.Streams->FindBatchDrawRange(
                static_cast<uint32_t>(params.ViewId), cascadeIdx,
                lookup.classKey, lookup.meshKey, params.Phase);
        if (!drawRange.IsValid() || !services.Device)
        {
            LogMeshDrawSkipDiagnostic(
                "depth", !services.Device ? "device-null" : "draw-range-invalid", params.ViewId,
                key.materialIndex, key.meshIndex,
                true, drawRange.IsValid(), 0ull, kInstGpuInstancesAddr,
                services.Device ? services.Device->GetCapabilities().supportsBufferDeviceAddress : false,
                services.Streams->GetRangeCount());
            return;
        }
        // Shared indirection buffer: arena-global firstInstance → one BDA for
        // every batch, slice, and cascade.
        const uint64_t slotIndirectionBda =
            services.Streams->GetSharedIndirectionAddress();
        if (slotIndirectionBda == 0 || kInstGpuInstancesAddr == 0)
        {
            LogMeshDrawSkipDiagnostic(
                "depth", slotIndirectionBda == 0 ? "indirection-bda-zero" : "instance-bda-zero",
                params.ViewId, key.materialIndex, key.meshIndex,
                true, true, slotIndirectionBda, kInstGpuInstancesAddr,
                services.Device->GetCapabilities().supportsBufferDeviceAddress,
                services.Streams->GetRangeCount());
            return;
        }

        pcInst.indirectionAddr  = slotIndirectionBda;
        pcInst.gpuInstancesAddr = kInstGpuInstancesAddr;
        std::span<const std::byte> pcBytes(
            reinterpret_cast<const std::byte*>(&pcInst), sizeof(pcInst));

        Engine::Renderer::DrawBindings drawBindings{};
        drawBindings.PushConstants = pcBytes;

        geometryBinder.BindMesh(drawVertexFlags, entryBindings);

        // Draw one parity segment with the depth pipeline compiled for its
        // winding. The mesh registry's index buffer + push constants are shared;
        // only the pipeline (front face) and the indirect offsets differ.
        auto issueSegment = [&](Rendering::FrontFace winding, bool crossfading,
                                const Rendering::GPUDrawStreamBuilder::BatchDrawSegment& seg)
        {
            const size_t   cmdOffset    = seg.cmdByteOffset;
            const size_t   countOffset  = seg.countByteOffset;
            const uint32_t maxDrawCount = seg.maxDrawCount;
            const ResolvedDepthPipeline rd = resolveDepthPipeline(winding, crossfading);
            if (!rd.pipeline.IsValid())
            {
                // Cold dither variant: skip THIS TAIL for the frame and let the
                // async compile heal it. The fading instance is then absent from
                // prepass depth for those frames — exactly the pre-design
                // behaviour, and bounded by the compile — while the colour pass
                // still draws it, so nothing vanishes. Skipping is the only safe
                // option: drawing the tail undithered here would put both levels
                // solidly into depth and z-kill the colour pass's dither.
                LogMeshDrawSkipDiagnostic(
                    "depth", "depth-pipeline-invalid", params.ViewId,
                    key.materialIndex, key.meshIndex,
                    true, true, slotIndirectionBda, kInstGpuInstancesAddr,
                    services.Device->GetCapabilities().supportsBufferDeviceAddress,
                    services.Streams->GetRangeCount());
                MarkUnderDraw(services, params, DepthUnderDrawKind::MissedDraws); // async depth-variant publish gate — heals on publish
                return;
            }
            const auto resolvedPipe = binder.BindMaterialForDraw(
                pass, *material, drawVertexFlags, drawBindings, rd.pipeline,
                rd.meta, rd.setCount, rd.setLayouts);
            if (!resolvedPipe.IsValid())
            {
                LogMeshDrawSkipDiagnostic(
                    "depth", "material-bind-invalid", params.ViewId,
                    key.materialIndex, key.meshIndex,
                    true, true, slotIndirectionBda, kInstGpuInstancesAddr,
                    services.Device->GetCapabilities().supportsBufferDeviceAddress,
                    services.Streams->GetRangeCount());
                MarkUnderDraw(services, params, DepthUnderDrawKind::MissedDraws); // bind-time publish gate — heals on publish
                return;
            }
            PushMeshDrawIssuedDiagnostic(
                "depth", params.ViewId, key.materialIndex, key.meshIndex,
                maxDrawCount,
                services.Streams ? services.Streams->GetRangeCount() : 0u);
            cmd->DrawIndexedIndirectCount(
                drawRange.recordBuffer,
                drawRange.countBuffer,
                maxDrawCount, // exact per-batch bound (snapshot capacity)
                /*stride=*/5u * sizeof(uint32_t),
                cmdOffset,
                countOffset);
            ++attribDrawsIssued;
            slotTally.Add(maxDrawCount);
        };

        // Segments() yields heads and crossfade tails, as the colour pass draws them: a fading instance's tail is its
        // only depth for pre-world consumers, and the shared dither keeps the two levels on disjoint pixels. Only a
        // camera slice has tails (DepthPassDrawsCrossfadeTails); a kept cascade draws one caster class's heads.
        const Rendering::FrontFace baseWinding = services.FrontFace;
        const auto segments = params.DrawnCasterClass ? drawRange.ClassSegments(*params.DrawnCasterClass)
                                                      : drawRange.Segments();
        // A valid range of a slice that splits caster classes has class segments. Without them a kept cascade's
        // pass draws nothing: its slice registration and its declare disagree on the kept cascade.
        assert(!params.DrawnCasterClass || segments.count > 0);
        for (const auto& sd : segments)
        {
            assert(!sd.crossfading || DepthPassDrawsCrossfadeTails(params.PassType));
            issueSegment(sd.mirrored ? Rendering::FlipWinding(baseWinding) : baseWinding,
                         sd.crossfading, sd.segment);
        }
    };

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
    if (runEntityDraws)
    {
        c.SetProfilerScope(producerNames[DrawProducerRegistry::kInstances].data());
        // A light-space pass keys each shared-depth-eligible caster on the sentinel of its side: the eligible
        // materials of one (mesh, side) share one range and the shared depth pipeline. A pass with cascade None keys
        // on the color class, in step with the color pass (prepass-collapse-2026-07-24).
        for (const auto& key : entityKeys)
        {
            // Cascade None (the camera prepass and the deforming-motion pass) keeps the color class; a light-space
            // pass resolves the depth class.
            const Rendering::MaterialDepthClass depthClass =
                cascadeIdx == Rendering::GPUDrawStreamBuilder::kCascadeIndexNone
                    ? Rendering::MaterialDepthClass::MaterialDependent
                    : services.Materials.GetMaterialDepthClass(key.materialIndex);
            const DrawStreamLookupKey lookup = ResolveDrawStreamLookupKey(key, cascadeIdx, depthClass, meshGroups);
            if (!meshGroups.empty() && lookup.meshKey == Rendering::MeshPoolGroupPlan::kAbsentGroup)
            {
                MarkUnderDraw(services, params, DepthUnderDrawKind::MissedDraws); // absent row under a live key — heals next frames
                continue;
            }
            // The first key that resolves a GPU range draws it. The set keeps the range when a guard then skips that
            // key: the alpha and transmission filters skip every key of one range alike, and a content guard marks the
            // under-draw. The CPU draw stream has an instance list for each (material, mesh) batch, so every key draws.
            const uint64_t rangeKey = (static_cast<uint64_t>(lookup.classKey) << 24) | lookup.meshKey;
            if (!services.CpuDrawStream && !drawnStreamRanges.insert(rangeKey).second)
                continue;
            recordEntityBatch(key, lookup);
        }
    }
    for (const auto& dc : depthCommands)
    {
        c.SetProfilerScope(producerNames[dc.Producer].data());
        recordContributorDraw(dc);
    }
    for (const auto& dc : fallbackHeads)
    {
        c.SetProfilerScope(producerNames[dc.Producer].data());
        recordContributorDraw(dc);
    }
    c.SetProfilerScope(nullptr);

    if (DrawAttributionEnabled())
    {
        LogDrawAttribution(DepthPassTag(params.PassType), params.ViewId, entityKeys.size(), attribDrawsIssued,
                           pass.PipelineBinds, pass.DescriptorBinds, !meshGroups.empty(),
                           0u /* group census logged by the color pass */);
    }

    binder.EndPass(pass);
}

} // namespace Engine::Renderer
} // namespace GameEngine
