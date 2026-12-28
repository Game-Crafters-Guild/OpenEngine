// RenderServicesWorldPass.cpp
// Part of the RenderServices implementation — split by concern from the
// former single RenderServices.cpp. All files define members of the same
// RenderServices class; shared file-scope helpers live in RenderServicesDetail.h.
#include "Engine/Rendering/RenderServices.h"
#include "Core/CpuProfiler.h"
#include "Engine/Rendering/IRenderFeature.h"

#include "Core/DebugMetrics.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/ParallaxReliefDepth.h"
#include "Engine/Rendering/DrawStreamLookupKey.h"
#include "Engine/Rendering/FrameSlotKeywords.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialBinder.h"
#include "Engine/Rendering/MaterialCompiler.h"
#include "Engine/Rendering/MaterialDeformationMargins.h"
#include "Engine/Rendering/PropCoverageFloor.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/ShaderGraphMaterial.h"
#include "Engine/Rendering/ViewLodPolicy.h"
#include "Rendering/Core/Pipeline/PipelineCache.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Geometry/VertexLayoutBuilder.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "Rendering/Materials/MaterialParamsLayout.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Assets/AssetManager.h"
#include "Assets/BinaryAsset.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Assets/TextureAsset.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Engine/Rendering/RTShadowMaskService.h"
#include "Engine/Rendering/ScreenSpaceShadows/ScreenSpaceShadowWorldPass.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Engine/Rendering/RetargetRenderFeature.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/Pipeline/ViewExposureHistory.h"
#include "Logger/Logger.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/BindlessResourceManager.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/DeviceFormatting.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Camera/CameraDerivation.h"
#include "Rendering/Core/CullingStrategy.h"
#include "Rendering/Core/FrustumCullingStrategy.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Passes/MsaaColorResolvePass.h"
#include "Rendering/Passes/SRGBEncodePass.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/Utils/BufferHelpers.h"
#include "Rendering/Utils/TextureUploadHelpers.h"
#include "Rendering/Utils/CubeLut/CubeLutFileParser.h"
#include "Rendering/Utils/CubeLut/CubeLutGpuUpload.h"
#include "Rendering/Core/NamedPushConstantWriter.h"
#include "Types/FlatSet.h"
#include "Types/StringId.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Common/MatrixUtils.h"

#include "Rendering/Core/ThreadingUtils.h"
#include "StickyGeometryBinder.h"

#include <algorithm>
#include <array>
#include <optional>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
#include "ForwardDrainOrder.h"
#include "MeshDrawIssuedTally.h"
#include "RenderServicesDetail.h"

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;

namespace
{
// Topology for a contributor's colour variant. Mesh-backed contributors carry
// theirs on the registry entry; the procedural ones (terrain, grass, ocean)
// have no mesh and expand an index range into triangles, which is also the
// topology MaterialVariantCook keys their rows with.
Rendering::PrimitiveTopology ContributorTopology(const Rendering::MeshGPUEntry* entry)
{
    return entry ? entry->topology : Rendering::PrimitiveTopology::TriangleList;
}

// The DDGI atlases and probe state a world pass samples through the bindings
// BuildPassResourcesRG adds under the DDGI keyword, imported for the pass to
// declare. DDGIGen writes them earlier in the frame and the bindings alone
// form no edge. Gated like those bindings: empty without the keyword or the feature.
DDGIProbeFeature::GatherReadsRG ImportDdgiGatherReads(RenderGraph::RGFrame& frame, DDGIProbeFeature* ddgi,
                                                      Rendering::MaterialKeyword passKeywords)
{
    if (!HasKeyword(passKeywords, Rendering::MaterialKeyword::DDGI) || !ddgi || !ddgi->IsInitialized())
        return {};
    return ddgi->ImportGatherReads(frame);
}

void DeclareDdgiGatherReads(RenderGraph::RGPassBuilder& p, const DDGIProbeFeature::GatherReadsRG& reads)
{
    for (const RenderGraph::RGTexture& atlas : reads.Atlases)
        if (atlas.IsValid())
            p.Read(atlas, RenderGraph::RGTextureRead::Sampled);
    for (const RenderGraph::RGBuffer& probeState : reads.ProbeStates)
        if (probeState.IsValid())
            p.Read(probeState, RenderGraph::RGBufferRead::Storage);
}

// Feature-owned MRT slices (the screen-space reflection G-buffer), attached verbatim: formats, clears
// and locations belong to the contributing provider.
void AttachExtraColors(RenderGraph::RGPassBuilder& p, const RenderServices::WorldPassTargetsRG& targets)
{
    for (uint32_t i = 0; i < targets.ExtraColorCount; ++i)
    {
        const auto& extra = targets.ExtraColor[i];
        if (!extra.Texture.IsValid())
            continue;
        if (extra.Resolve.IsValid())
            p.AttachColorResolve(extra.Location, extra.Texture, extra.Resolve, extra.Ops);
        else
            p.AttachColor(extra.Location, extra.Texture, extra.Ops);
    }
}

// The reads the forward fog's textures need (forward_fog.glsl): the sky backdrop, bound on every pass
// (BuildPassResourcesRG), and the froxel volume on VolumetricFog-keyword passes.
void DeclareForwardFogReads(RenderGraph::RGPassBuilder& p, const RenderServices::WorldPassTargetsRG& targets,
                            Rendering::MaterialKeyword passKeywords)
{
    if (targets.SkyBackdrop.IsValid())
        p.Read(targets.SkyBackdrop, RenderGraph::RGTextureRead::Sampled);
    if (targets.VolumetricFog.IsValid() && HasKeyword(passKeywords, Rendering::MaterialKeyword::VolumetricFog))
        p.Read(targets.VolumetricFog, RenderGraph::RGTextureRead::Sampled);
    if (targets.VolumetricClouds.IsValid() && HasKeyword(passKeywords, Rendering::MaterialKeyword::VolumetricClouds))
        p.Read(targets.VolumetricClouds, RenderGraph::RGTextureRead::Sampled);
}

// The froxel volume a VolumetricFog-keyword pass samples (ge_volumetricFog): the integrated grid,
// a transient of the frame, so its physical texture exists only at record time.
void BindVolumetricFogVolume(RenderGraph::RGContext& ctx, RenderGraph::RGTexture volume, SamplerHandle sampler,
                             ResolvedPassResources& res)
{
    if (!volume.IsValid())
        return;
    if (const TextureHandle texture = ctx.GetTexture(volume); texture.IsValid())
        res.Textures.PushBack({HashStringId("ge_volumetricFog"), texture, sampler});
}

// The prop coverage census (GE_PROP_CENSUS=1, a diagnostic, off by default): how many frustum-visible instances a
// scatter coverage floor would cull. It reads Rendering::LodProjection::Coverage with no bias and no HZB occlusion,
// so its count is an upper bound of the scatter's candidates.
bool PropCensusEnabled()
{
    static const bool kEnabled = []
    {
        const char* v = std::getenv("GE_PROP_CENSUS");
        return v != nullptr && v[0] != '\0' && v[0] != '0';
    }();
    return kEnabled;
}

void LogPropCoverageCensus(const Rendering::GPUScene& gpuScene,
                           const Rendering::CameraData& cam, uint32_t viewId,
                           uint32_t viewportW, uint32_t viewportH, uint32_t worldKey)
{
    const Rendering::LodProjection projection = ViewLodPolicy::Projection(cam);
    if (projection.ScaleY <= 0.0f || viewportH == 0u)
        return;

    // The census runs in the frame of the camera's render origin sector: viewProjRel planes,
    // each sector-local center composed against the sector.
    const Mathematics::Vector3Int originSector = CameraRenderOriginSector(cam);
    const Mathematics::Vector3 eye = CameraEyeRelativeToOrigin(cam);
    Rendering::Vector4 planes[6];
    Rendering::ExtractFrustumPlanes(cam.viewProjRel, planes);

    uint32_t visible = 0, subFloor = 0, subAdmit = 0, sub1 = 0, sub2 = 0, sub4 = 0, sub8 = 0;
    const float floorNdc = Rendering::CoverageFloorNdc(
        Rendering::kMinPropCoveragePx, Rendering::kCoverageFloorReferenceHeightPx);
    const float admitNdc =
        Rendering::CoverageFloorAdmitNdc(floorNdc, Rendering::kCoverageFloorHysteresis);
    for (const Rendering::GPUInstance& inst : gpuScene.GetInstances())
    {
        if (inst.meshIndex == 0xFFFFFFFFu)
            continue; // tombstone
        if (worldKey != 0u && Rendering::UnpackWorldKey16(inst.flags) != worldKey)
            continue;
        const Rendering::Vector3 center = Rendering::SectorLocalPointRelativeTo(
            inst.boundingCenter, inst.sectorPacked[0], inst.sectorPacked[1], originSector);
        if (!Rendering::TestSphereFrustum(center, DeformedCullRadius(inst, {}), planes))
            continue;
        ++visible;
        const float dx   = eye.x - center.x;
        const float dy   = eye.y - center.y;
        const float dz   = eye.z - center.z;
        const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float covNdc = projection.Coverage(inst.boundingRadius, dist);
        // The recommended floor's candidate set (base threshold + the band top).
        if (covNdc < floorNdc)
            ++subFloor;
        if (covNdc < admitNdc)
            ++subAdmit;
        // Device-pixel context at this viewport height.
        const float covPx = covNdc * static_cast<float>(viewportH);
        if (covPx < 1.0f)
            ++sub1;
        if (covPx < 2.0f)
            ++sub2;
        if (covPx < 4.0f)
            ++sub4;
        if (covPx < 8.0f)
            ++sub8;
    }
    if (visible == 0u)
        return;
    Logger::Log::Info(
        "[PropCensus] view={} vp={}x{} visible={} | floor@{}px/1080ref: below={} ({:.2f}%) "
        "inBandTop={} ({:.2f}%) | actualPx <1:{} <2:{} <4:{} <8:{}",
        viewId, viewportW, viewportH, visible, Rendering::kMinPropCoveragePx, subFloor,
        100.0 * subFloor / visible, subAdmit, 100.0 * subAdmit / visible, sub1, sub2, sub4,
        sub8);
}

// True when a forward command pass over `targets` draws straight into the pipeline's resolve target: MSAA is off.
bool ForwardPassRendersIntoResolve(const Rendering::RenderGraph::RGFrame& frame,
                                   const RenderServices::WorldPassTargetsRG& targets)
{
    if (!targets.ResolveFromPipeline || !targets.Color.IsValid() || !targets.Resolve.IsValid() ||
        targets.Resolve.Id == targets.Color.Id)
        return false;
    return frame.Graph().ResourceDesc(targets.Color.Id).SampleCount <= 1u &&
           frame.Graph().ResourceDesc(targets.Resolve.Id).SampleCount == 1u;
}

// The pipeline format key the world pass draws with, from the attachments it declares: the colour
// target it renders into (the resolve target when MSAA is off and the pass renders straight into
// it), the providers' extra colour slices and the depth target. Empty when an attachment is a
// formatless import, whose format only the record context can query.
std::optional<Rendering::PipelineFormatKey> WorldColorFormatKey(const Rendering::RenderGraph::RGFrame& frame,
                                                                const RenderServices::WorldPassTargetsRG& targets,
                                                                bool rendersIntoResolve)
{
    namespace RenderGraph = Rendering::RenderGraph;
    std::array<RenderGraph::RGAttachmentKeyInput, RenderServices::WorldPassTargetsRG::kMaxExtraColorAttachments + 2>
        inputs{};
    uint32_t count = 0;
    const auto add = [&](RenderGraph::RGTexture texture, uint32_t slot, bool isDepth) {
        const RenderGraph::RGResourceDesc& desc = frame.Graph().ResourceDesc(texture.Id);
        inputs[count++] = {slot, isDepth, static_cast<Rendering::TextureFormat>(desc.Format), desc.SampleCount};
        return desc.Format != 0u;
    };
    bool resolved = true;
    if (targets.Color.IsValid())
        resolved &= add(rendersIntoResolve ? targets.Resolve : targets.Color, 0u, false);
    for (uint32_t i = 0; i < targets.ExtraColorCount; ++i)
        if (targets.ExtraColor[i].Texture.IsValid())
            resolved &= add(targets.ExtraColor[i].Texture, targets.ExtraColor[i].Location, false);
    if (targets.Depth.IsValid())
        resolved &= add(targets.Depth, 0u, true);
    if (!resolved || count == 0)
        return std::nullopt;
    return RenderGraph::DeriveFormatKey(inputs.data(), count, Rendering::TextureFormat{});
}

// Declaration and recording can run on different threads. Keep the scratch capacity on each thread.
FlatSet<uint64_t>& BeginColorDrawClaims(size_t count)
{
    thread_local FlatSet<uint64_t> claimed;
    claimed.Clear();
    claimed.Reserve(count);
    return claimed;
}

// One indirect draw per (color class, pool group): the first key of a group draws it.
// A key that a draw guard skips still claims its group for this frame.
bool ClaimConsolidatedDraw(FlatSet<uint64_t>& drawnGroups, const DrawStreamLookupKey& lookup)
{
    if (lookup.meshKey == Rendering::MeshPoolGroupPlan::kAbsentGroup)
        return false; // dead mesh row: its instances reject themselves on the GPU
    const uint64_t drawKey = (static_cast<uint64_t>(lookup.classKey) << 24) | lookup.meshKey;
    return drawnGroups.Insert(drawKey);
}

// The view's ViewParams and ExposureHistory that the pipeline publishes this frame, as the MSAA color
// resolve's inputs (Pipeline::MsaaResolveViewBuffersFor).
Passes::MsaaResolveViewBuffers PipelineMsaaResolveViewBuffers(const Pipeline::RenderPipelineInstance* instance,
                                                              const RenderGraph::RGFrame& frame, ViewId viewId,
                                                              BufferHandle placeholder)
{
    Pipeline::PipelineBufferBindingRG viewParams{};
    Pipeline::PipelineBufferBindingRG exposureHistory{};
    if (const Pipeline::PipelineFrameResources* resources = instance ? instance->FrameResourcesFor(&frame) : nullptr)
        resources->ForEachBufferBinding(
            viewId,
            [&viewParams, &exposureHistory](StringId nameId, const Pipeline::PipelineBufferBindingRG& binding)
            {
                constexpr StringId kViewParams = HashStringId(Pipeline::Names::Res::ViewParams);
                constexpr StringId kExposureHistory = HashStringId(Pipeline::Names::Res::ExposureHistory);
                if (nameId == kViewParams)
                    viewParams = binding;
                else if (nameId == kExposureHistory)
                    exposureHistory = binding;
            });
    return Pipeline::MsaaResolveViewBuffersFor(viewParams, exposureHistory, placeholder);
}

// True when the pass has the keyword of every kFrameSlotKeywords slot in `resources`. The binder calls such a
// slot "left out on purpose" on a pass without its keyword, so a slot written on any other pass must leave the table.
[[maybe_unused]] bool FrameSlotsHaveTheirKeywords(const ResolvedPassResources& resources,
                                                  Rendering::MaterialKeyword passKeywords)
{
    for (const ResolvedPassResources::TextureEntry& entry : resources.Textures)
    {
        const FrameSlotKeyword* slot = FindFrameSlotKeyword(entry.Name);
        if (slot && !HasKeyword(passKeywords, slot->Keyword))
            return false;
    }
    return true;
}

// Inserts or replaces the texture entry of `name` in `resources`; the last call for a name wins.
void UpsertPassTexture(ResolvedPassResources& resources, StringId name, Rendering::TextureHandle handle,
                       Rendering::SamplerHandle sampler)
{
    if (!handle.IsValid() || !sampler.IsValid())
        return;
    for (ResolvedPassResources::TextureEntry& entry : resources.Textures)
    {
        if (entry.Name == name)
        {
            entry = {name, handle, sampler};
            return;
        }
    }
    resources.Textures.PushBack({name, handle, sampler});
}

// Whether the colour draw of `key` reads the relief depth the prepass wrote (ParallaxDepthFromPrepass).
bool ColorDrawReadsPrepassReliefDepth(const WorldDrawBuilder::BatchKey& key, ReliefDepthSource source)
{
    return key.material != nullptr &&
           Rendering::HasKeyword(WorldPassReliefDepthKeywords(key.material->GetVariantKey().materialKeywords,
                                                              key.material->GetAlphaMode(), source),
                                 Rendering::MaterialKeyword::ParallaxDepthFromPrepass);
}

} // namespace

bool ForwardDrawGroups::UsesOpaqueSpan(const WorldDrawBuilder::ViewBatchState& view,
                                        std::span<const WorldDrawBuilder::BatchKey> keys)
{
    // A pass with inline glass or an unsorted blend list walks the whole view instead.
    const auto& opaque = view.Spans[static_cast<size_t>(WorldDrawBuilder::KeySpan::OpaqueColor)];
    return keys.data() == opaque.data() && keys.size() == opaque.size();
}

void ForwardDrawGroups::Prepare(WorldDrawBuilder& builder, Rendering::ViewId viewId,
                                const Rendering::MeshPoolGroupPlan& groups,
                                std::span<const WorldDrawBuilder::BatchKey> keys)
{
    const auto meshGroups = groups.MeshToGroupSpan();
    if (keys.size() < 2 || meshGroups.empty() || Find(builder, viewId, groups, keys))
        return;
    auto* view = builder.m_Views.Find(viewId);
    if (!view || !UsesOpaqueSpan(*view, keys))
        return;

    // Claim ranges in the same order as the recorder, including additive materials in the blend phase.
    // Visibility, draw guards and bindings are still resolved separately for each pass.
    view->DrawGroups = nullptr;
    view->OpaqueDraws.clear();
    view->MaterialEpoch = Material::GetGlobalContentEpoch();
    auto& claimed = BeginColorDrawClaims(keys.size());
    DrainWorldForwardOpaqueFirst(keys, {}, [&](const WorldDrawBuilder::BatchKey& key)
    {
        const auto lookup = ResolveDrawStreamLookupKey(key, Rendering::GPUDrawStreamBuilder::kCascadeIndexNone,
                                                       Rendering::MaterialDepthClass::MaterialDependent, meshGroups);
        if (ClaimConsolidatedDraw(claimed, lookup))
            view->OpaqueDraws.push_back(key);
    }, [](const DrawCommand&) {});
    view->GroupWalk = groups.ResidencyStats().Walks;
    view->DrawGroups = &groups;
}

std::optional<std::span<const WorldDrawBuilder::BatchKey>> ForwardDrawGroups::Find(
    const WorldDrawBuilder& builder, Rendering::ViewId viewId, const Rendering::MeshPoolGroupPlan& groups,
    std::span<const WorldDrawBuilder::BatchKey> keys)
{
    const auto* view = builder.m_Views.Find(viewId);
    if (!view || view->DrawGroups != &groups || view->GroupWalk != groups.ResidencyStats().Walks ||
        view->MaterialEpoch != Material::GetGlobalContentEpoch() || !UsesOpaqueSpan(*view, keys))
        return std::nullopt;
    return view->OpaqueDraws;
}

ResolvedPassResources RenderServices::BuildPassResourcesRG(
    Rendering::RenderGraph::RGFrame& frame,
    Rendering::ViewId viewId,
    Rendering::MaterialKeyword passKeywords,
    const WorldPassTargetsRG* targets,
    Rendering::BufferHandle camBuf,
    uint64_t camOffset)
{
    using namespace ::GameEngine::Rendering;

    ResolvedPassResources resources;
    if (!m_Device)
        return resources;

    for (const auto& [nameId, buf] : m_FallbackBuffers)
        UpsertPassBuffer(resources, nameId, buf);

    if (const auto* pv = m_ViewRegistry.FindPerView(viewId))
    {
        const auto lightBuffer = pv->CurrentLightBuffer();
        if (lightBuffer.IsValid())
        {
            UpsertPassBuffer(resources, HashStringId("LightUBO"), lightBuffer);
            UpsertPassBuffer(resources, HashStringId("Light"),    lightBuffer);
        }
    }

    // Frame-guarded probe: an entry written by a different frame stream (or a
    // stale incarnation of this one) holds dead frame-local ids — treat as
    // absent. (Frame, FrameIndex), never pointer alone.
    const ViewFrameRG* vfr = FindViewFrameRGFor(frame, viewId);

    // AreaShadowData: the area arm's same-frame upload alloc (it was written
    // at that arm's declaration; the entry exists only when the arm declared).
    if (vfr && vfr->AreaShadowData.Valid())
    {
        UpsertPassBuffer(resources, HashStringId("AreaShadowData"), vfr->AreaShadowData.Buffer,
            vfr->AreaShadowData.Offset, sizeof(AreaShadowDataGPU));
    }
    if (vfr && vfr->SpotShadowData.Valid())
    {
        UpsertPassBuffer(resources, HashStringId("SpotShadowData"), vfr->SpotShadowData.Buffer,
            vfr->SpotShadowData.Offset, sizeof(SpotShadowDataGPU));
    }
    // MotionParams: the motion variant's per-view block, written at the
    // producer's declaration. Bound by the block's reflected INSTANCE
    // name; the zero fallback above covers every view whose producer did not
    // run, so the binding exists on every draw either way.
    if (vfr && vfr->DeformationMotion.Valid())
    {
        UpsertPassBuffer(resources, HashStringId(kDeformationMotionParamsName), vfr->DeformationMotion.Buffer,
            vfr->DeformationMotion.Offset, sizeof(DeformationMotionParamsGPU));
    }
    // MotionHistory: the scatter's per-instance rendered level and phase
    // history for this frame, the channel the motion variant reads validity
    // from. Present on every view whose camera slices ask for the history —
    // and the motion variant is the only program that declares the binding,
    // so nothing else is affected by its absence.
    if (m_DrawStreamBuilder)
    {
        const auto history =
            m_DrawStreamBuilder->GetRenderedHistoryForRead(static_cast<uint32_t>(viewId));
        if (history.IsValid())
            UpsertPassBuffer(resources, HashStringId("MotionHistory"), history.Buffer, 0, history.Bytes);
    }
    if (vfr && vfr->PointShadowData.Valid())
    {
        // M1: variable-length std430 slot array (budget * sizeof(PointShadowSlotGPU)).
        UpsertPassBuffer(resources, HashStringId("PointShadowData"), vfr->PointShadowData.Buffer,
            vfr->PointShadowData.Offset, vfr->PointShadowData.Bytes);
    }

    // Pipeline buffer bindings from the frame blackboard (the RenderGraph replacement
    // for ForEachBufferRef). Same upsert position as the old block: after the
    // fallbacks so pipeline entries OVERRIDE the fallback ShadowData/
    // ViewParams names, before MaterialParams/Cam. Upload allocs arrive as
    // {Buffer, Offset, Size}; device-local pool imports as whole-buffer
    // physicals.
    // The shadow views' ViewParams enter no table here: BuildShadowPassResources binds them in its own.
    if (auto* instance = m_FrameOrchestrator.PipelineInstanceForFrame(frame))
    {
        if (const auto* fr = instance->FrameResourcesFor(&frame))
        {
            fr->ForEachBufferBinding(
                viewId,
                [&resources](StringId nameId, const Pipeline::PipelineBufferBindingRG& binding)
                {
                    constexpr StringId kShadowViewParams = HashStringId(Pipeline::Names::Res::ShadowViewParams);
                    if (nameId != kShadowViewParams)
                        UpsertPassBuffer(resources, nameId, binding.Buffer, binding.Offset, binding.Size);
                });
        }
    }

    if (const auto materialParams = m_MaterialSystem.PackedMaterialParams();
        materialParams.Buffer.IsValid())
        UpsertPassBuffer(resources, HashStringId("MaterialParams"), materialParams.Buffer,
            materialParams.Offset, materialParams.Size);

    if (auto paletteBuf = GetSkinPaletteAtlas().GetBuffer(); paletteBuf.IsValid())
        UpsertPassBuffer(resources, HashStringId("BonePaletteAtlas"), paletteBuf);

    // Compatibility profile: the vertex stage reads GPUScene instances through a
    // set-0 SSBO instead of a device address, by way of this view's instance
    // index list (instance_io.glsl). Bound for every pass because entity draws
    // exist in both the colour and depth families; a view that draws nothing
    // keeps the fallback list.
    if (m_Profile.IsCompat())
    {
        if (auto* gpuScene = GetGPUScene(); gpuScene && gpuScene->GetInstanceBuffer().IsValid())
            UpsertPassBuffer(resources, HashStringId("GPUInstances"), gpuScene->GetInstanceBuffer());
        const ViewFrameRG::UploadedBuffer list = UploadCompatInstanceList(frame, viewId);
        if (list.Valid())
            UpsertPassBuffer(resources, HashStringId(CpuDrawStreamBuilder::kIndexListBindingName), list.Buffer, list.Offset, list.Bytes);
    }

    if (camBuf.IsValid())
        UpsertPassBuffer(resources, HashStringId("Cam"), camBuf, camOffset, sizeof(CameraData));

    {
        // ge_sceneDepth: prefer the single-sample resolved depth so materials
        // sampling it as sampler2D work at any MSAA level. Targets must be
        // imports (pool/external) — PhysicalTexture asserts on a transient,
        // which is the documented constraint of this declaration-time table.
        //
        // The last resort is the area/spot shadow fallback, shared for its
        // shape (1x1 D32) and, more importantly, its VALUE: its texel is
        // reverse-Z FAR, which reads as "no opaque surface in front of me" —
        // the no-op every consumer of this binding wants. Depth passes pass a
        // null `targets` and land here by design.
        //
        // Consumers texelFetch this by SCREEN coordinate, so on the 1x1
        // fallback only (0,0) is in bounds; the rest are out-of-range fetches,
        // which no robustness feature is enabled to define. Keep any new
        // consumer clamped to textureSize(ge_sceneDepth, 0), not to
        // ge_screenSize.
        TextureHandle sceneDepth = m_AreaShadowFallbackTexture;
        if (targets)
        {
            // The attachment stands in only when it is an import: a multisampled view without a
            // DepthResolve node has no View.DepthResolved, and the late transparents' attachment is
            // then their own one-sample copy, a transient, so they keep the fallback.
            const Rendering::RenderGraph::RGTexture depthTex =
                targets->DepthResolved.IsValid() ? targets->DepthResolved : targets->Depth;
            if (depthTex.IsValid() && frame.Graph().IsImported(depthTex.Id))
            {
                const TextureHandle viewDepth = frame.PhysicalTexture(depthTex);
                if (viewDepth.IsValid())
                    sceneDepth = viewDepth;
            }
        }
        UpsertPassTexture(resources, HashStringId("ge_sceneDepth"), sceneDepth,
                   m_Textures->GetSampler(Rendering::SamplerPreset::LinearClamp));
    }

    // ge_gtao: the GTAO result (rgba8: encoded world bent normal, visibility in a) on GTAO
    // passes; otherwise the (0,0,0,1) black texture, which the consumer reads as no occlusion
    // and no bent normal.
    {
        TextureHandle gtao = m_Textures->GetDefaultBlackTexture();
        if (HasKeyword(passKeywords, MaterialKeyword::GTAO) && targets && targets->GTAO.IsValid())
        {
            const TextureHandle viewGtao = frame.PhysicalTexture(targets->GTAO);
            if (viewGtao.IsValid())
                gtao = viewGtao;
        }
        UpsertPassTexture(resources, HashStringId("ge_gtao"), gtao,
                   m_Textures->GetSampler(Rendering::SamplerPreset::LinearClamp));
    }

    // ge_skyBackdrop: what the sky pass draws its backdrop from, for the height fog's colour taken
    // from the sky (forward_fog.glsl). Bound whatever the keywords: the terrain and the grass draw in
    // this pass with the keywords their nodes chose, and every set this pass hands out must carry it.
    // Black without a sky; the fog reads it only when its colour source names the sky.
    if (targets)
    {
        TextureHandle backdrop = m_Textures->GetDefaultBlackTexture();
        if (targets->SkyBackdrop.IsValid())
        {
            const TextureHandle viewBackdrop = frame.PhysicalTexture(targets->SkyBackdrop);
            if (viewBackdrop.IsValid())
                backdrop = viewBackdrop;
        }
        UpsertPassTexture(resources, HashStringId("ge_skyBackdrop"), backdrop,
                   m_Textures->GetSampler(Rendering::SamplerPreset::LinearRepeat));
    }

    // ge_volumetricFogIrradiance: the IBL irradiance cube the volumetric fog lights its continuation
    // past the volume with (volumetric_fog_forward.glsl), as its composite does. The volume itself
    // is a transient of the frame, bound at record time (BindVolumetricFogVolume).
    if (HasKeyword(passKeywords, MaterialKeyword::VolumetricFog))
    {
        TextureHandle irradiance = m_Textures->GetDefaultBlackCubeTexture();
        SamplerHandle cubeSampler = m_Textures->GetSampler(Rendering::SamplerPreset::LinearClamp);
        if (auto* ibl = GetFeature<ImageBasedLightingFeature>(); ibl && ibl->IsInitialized())
        {
            irradiance = ibl->GetIrradianceCube();
            cubeSampler = ibl->GetCubeSampler();
        }
        UpsertPassTexture(resources, HashStringId("ge_volumetricFogIrradiance"), irradiance, cubeSampler);
    }

    // ge_volumetricClouds: the view's resolved clouds (a pool texture of the graph), for the blended
    // surfaces drawn after the clouds composite that stand beyond them (forward_fog.glsl).
    if (HasKeyword(passKeywords, MaterialKeyword::VolumetricClouds) && targets && targets->VolumetricClouds.IsValid())
    {
        const TextureHandle clouds = frame.PhysicalTexture(targets->VolumetricClouds);
        UpsertPassTexture(resources, HashStringId("ge_volumetricClouds"), clouds.IsValid() ? clouds : m_Textures->GetDefaultWhiteTexture(),
                   m_Textures->GetSampler(Rendering::SamplerPreset::LinearClamp));
    }

    // ge_rtShadowMask: the ray-query directional shadow mask (R8, 1 = lit).
    // Bound only on RTShadowMask-keyword passes (set when the RT lane produced
    // a mask for the view this frame), so non-RT variants never declare or
    // expect binding 28. The fallback is the 1x1 WHITE texture — fully lit,
    // i.e. "no shadow", never garbage — kept defensively for a pass whose
    // keyword is set but whose physical import failed.
    if (HasKeyword(passKeywords, MaterialKeyword::RTShadowMask))
    {
        TextureHandle mask = m_Textures->GetDefaultWhiteTexture();
        if (vfr && vfr->RTShadowMask.IsValid())
        {
            const TextureHandle viewMask = frame.PhysicalTexture(vfr->RTShadowMask);
            if (viewMask.IsValid())
                mask = viewMask;
        }
        UpsertPassTexture(resources, HashStringId("ge_rtShadowMask"), mask,
                   m_Textures->GetSampler(Rendering::SamplerPreset::PointClamp));
    }

    if (HasKeyword(passKeywords, MaterialKeyword::ScreenSpaceShadows) &&
        vfr && vfr->ScreenSpaceShadowMask.IsValid())
    {
        // R32_UINT: the keyword is armed only after the service has validated
        // this physical import. A normalized-colour fallback is not type-compatible.
        UpsertPassTexture(resources, HashStringId("ge_screenSpaceShadowMask"),
                   frame.PhysicalTexture(vfr->ScreenSpaceShadowMask),
                   m_Textures->GetSampler(Rendering::SamplerPreset::PointClamp));
    }

    // ge_sceneColor: the scene-colour grab the pass declares a sampled read of (WorldPassTargetsRG::SceneGrab).
    // Bound only on SceneColorGrab-keyword passes, so other variants never declare binding 22. The 1x1 black
    // fallback keeps the descriptor valid when the target has no physical texture.
    if (HasKeyword(passKeywords, MaterialKeyword::SceneColorGrab))
    {
        TextureHandle sceneColor = m_Textures->GetDefaultBlackTexture();
        if (targets && targets->SceneGrab.IsValid())
        {
            const TextureHandle grab = frame.PhysicalTexture(targets->SceneGrab);
            if (grab.IsValid())
                sceneColor = grab;
        }
        UpsertPassTexture(resources, HashStringId("ge_sceneColor"), sceneColor,
                   m_Textures->GetSampler(Rendering::SamplerPreset::LinearClamp));
    }

    if (HasKeyword(passKeywords, MaterialKeyword::Shadows))
    {
        const StringId kShadowMapName        = HashStringId("ge_shadowMapArray");
        const StringId kShadowMomentsName    = HashStringId("ge_shadowMomentsArray");
        const StringId kAreaShadowMapName    = HashStringId("ge_areaShadowMap");
        const StringId kAreaShadowMapRawName = HashStringId("ge_areaShadowMapRaw");
        const StringId kSpotShadowMapName    = HashStringId("ge_spotShadowMap");
        const StringId kPointShadowMapName   = HashStringId("ge_pointShadowMap");

        // Prefer this frame's pool import — the SAME physical the cascade arm
        // attached. The feature cache is the second door to the same physical
        // (frame-stamped, so it reports absence rather than a handle whose image
        // the pool may have freed), and the typed 1x1 fallback closes the gap so
        // shadowed materials never sample an unwritten descriptor.
        auto* feature = GetFeature<ShadowMapRenderFeature>();
        TextureHandle shadowTex{};
        if (vfr && vfr->ShadowMapArray.IsValid())
            shadowTex = frame.PhysicalTexture(vfr->ShadowMapArray);
        if (!shadowTex.IsValid() && feature && feature->IsInitialized())
            shadowTex = feature->GetShadowMapTexture(viewId, frame);

        if (!shadowTex.IsValid())
        {
            // No cascade array for this view this frame. When none was owed that
            // is ordinary authoring — a terrain scene with nothing casting, an
            // area-lit scene with no casting directional, a thumbnail camera
            // before its first update — and a fully-lit fallback is the right
            // answer, silently. When one WAS owed the arm committed to importing
            // and then produced nothing, so the absence is a producer bug:
            // reported in ALL configs, because GE_DEV_DIAG is undefined in
            // Release and an assert-only diagnostic would ship mute.
            if (vfr && vfr->CascadeArrayOwed)
            {
                const auto health = m_Device ? m_Device->GetDeviceHealth()
                                             : Rendering::DeviceHealth::Healthy;
                if (health == Rendering::DeviceHealth::Healthy)
                {
                    Logger::Log::Error(
                        "[Shadows] view {}: the cascade arm committed to importing but no array is "
                        "live for this frame; binding the 1x1 fallback (everything reads lit). A "
                        "producer/declaration-order bug",
                        static_cast<uint32_t>(viewId));
#if defined(GE_DEV_DIAG)
                    assert(false && "cascade array missing after the arm committed to importing");
#endif
                }
                else
                {
                    // Rebuilding / AwaitingReprovision: a transient the recovery
                    // path must survive, not a producer bug.
                    Logger::Log::Warning(
                        "[Shadows] view {}: no cascade array during device recovery ({}); binding "
                        "the 1x1 fallback",
                        static_cast<uint32_t>(viewId),
                        Rendering::DeviceHealthToString(health));
                }
            }
            shadowTex = m_CascadeShadowFallbackTexture;
        }

        // ge_shadowMapArray is declared STATICALLY by every Shadows-keyword
        // receiver, so binding 9 must be written on every such pass or the
        // descriptor keeps the recycled set's previous occupant (the VUID-08114
        // family). The keyword is blueprint-driven and never consults the shadow
        // feature, so a Shadows pass can run with no ShadowMap node at all: both
        // sampler sources above are feature-owned and absent on exactly that
        // path. RenderServices owns the last resort so the pair is unconditional.
        SamplerHandle shadowSampler{};
        if (const auto* shadowRes = m_ViewRegistry.GetViewShadowResources(viewId))
            shadowSampler = shadowRes->shadowSampler;
        if (!shadowSampler.IsValid() && feature && feature->IsInitialized())
            shadowSampler = feature->GetShadowSampler();
        if (!shadowSampler.IsValid())
            shadowSampler = GetCascadeShadowSampler();
        if (shadowTex.IsValid() && shadowSampler.IsValid())
        {
            UpsertPassTexture(resources, kShadowMapName, shadowTex, shadowSampler);
            // The compat profile's raw-depth read of the same array (PCSS's blocker
            // search, DPCF), a samplerless texture: the sampler is carriage only.
            if (Rendering::IsCompatShaderProfile())
                UpsertPassTexture(resources, HashStringId("ge_shadowMapRaw"), shadowTex, shadowSampler);
        }
        else
        {
            // Both operands are engine-owned device defaults by this point, so
            // reaching here means provisioning itself failed. The binder fails
            // OPEN on an entry it cannot resolve — it skips the slot with a
            // warning that does not name this cause — so say it here.
            Logger::Log::Error(
                "[Shadows] view {}: ge_shadowMapArray cannot be bound (texture {}, sampler {}); "
                "binding 9 will be left unwritten. The cascade fallback resources failed to "
                "provision — see CreateShadowFallbackResources",
                static_cast<uint32_t>(viewId), shadowTex.IsValid() ? "ok" : "MISSING",
                shadowSampler.IsValid() ? "ok" : "MISSING");
            assert(false && "cascade shadow fallback texture/sampler not provisioned");
        }

        if (feature && feature->IsInitialized())
        {
            auto momentsTex = feature->GetMsmMomentsTextureForBinding(viewId, frame);
            auto momentsSampler = feature->GetMsmSampler();
            if (momentsTex.IsValid() && momentsSampler.IsValid())
                UpsertPassTexture(resources, kShadowMomentsName, momentsTex, momentsSampler);
        }

        // Glass transmittance cascade (translucent shadows). The real per-cascade tint
        // array exists only for views with glass casters; otherwise bind a 1x1 white
        // array so the receiver's tint sample is a no-op. Plain linear sampler (it's a
        // colour array, not depth-compare).
        const StringId kTransmittanceName = HashStringId("ge_transmittanceShadowArray");
        TextureHandle tintTex{};
        if (vfr && vfr->TransmittanceShadowArray.IsValid())
            tintTex = frame.PhysicalTexture(vfr->TransmittanceShadowArray);
        if (!tintTex.IsValid())
            tintTex = m_TransmittanceShadowFallback;
        if (tintTex.IsValid())
            UpsertPassTexture(resources, kTransmittanceName, tintTex,
                       m_Textures->GetSampler(Rendering::SamplerPreset::LinearClamp));

        TextureHandle areaShadowTex{};
        if (vfr && vfr->AreaShadowMap.IsValid())
            areaShadowTex = frame.PhysicalTexture(vfr->AreaShadowMap);
        if (!areaShadowTex.IsValid())
            areaShadowTex = m_AreaShadowFallbackTexture;
        auto areaShadowSampler = GetAreaShadowSampler();
        if (areaShadowTex.IsValid() && areaShadowSampler.IsValid())
            UpsertPassTexture(resources, kAreaShadowMapName, areaShadowTex, areaShadowSampler);
        auto areaShadowRawSampler = GetAreaShadowRawSampler();
        if (areaShadowTex.IsValid() && areaShadowRawSampler.IsValid())
            UpsertPassTexture(resources, kAreaShadowMapRawName, areaShadowTex, areaShadowRawSampler);

        TextureHandle spotShadowTex{};
        if (vfr && vfr->SpotShadowMap.IsValid())
            spotShadowTex = frame.PhysicalTexture(vfr->SpotShadowMap);
        if (!spotShadowTex.IsValid())
            spotShadowTex = m_AreaShadowFallbackTexture;
        auto spotShadowSampler = GetSpotShadowSampler();
        if (spotShadowTex.IsValid() && spotShadowSampler.IsValid())
            UpsertPassTexture(resources, kSpotShadowMapName, spotShadowTex, spotShadowSampler);

        TextureHandle pointShadowTex{};
        if (vfr && vfr->PointShadowMap.IsValid())
            pointShadowTex = frame.PhysicalTexture(vfr->PointShadowMap);
        if (!pointShadowTex.IsValid())
            pointShadowTex = m_PointShadowFallbackTexture;
        auto pointShadowSampler = GetPointShadowSampler();
        if (pointShadowTex.IsValid() && pointShadowSampler.IsValid())
            UpsertPassTexture(resources, kPointShadowMapName, pointShadowTex, pointShadowSampler);
    }

    // Image-based lighting: bind the engine-shared environment cubes + BRDF LUT +
    // EnvData UBO by their reflected GLSL names (see ibl.glsl). The feature seeds
    // always-valid ambient-fallback cubes in Initialize, so UpsertPassTexture's
    // invalid-handle early-out only skips before the feature is initialized (the
    // IBLGen node initializes it ahead of the world pass). The EnvData reflected
    // name is the instance "Env"; a zero-filled "Env" fallback (registered with
    // the other fallback buffers) covers the pre-init frame.
    if (HasKeyword(passKeywords, MaterialKeyword::IBL))
    {
        if (auto* ibl = GetFeature<ImageBasedLightingFeature>(); ibl && ibl->IsInitialized())
        {
            if (auto* iblSource = ibl->GetEnvironmentSource(); iblSource && iblSource->HasActiveContent())
                ibl->SetIblIntensity(std::max(0.0f, iblSource->IblIntensity()));
            else
                ibl->SetIblIntensity(0.0f);
            // A reflection-probe capture with CaptureEnvironment off binds the
            // zero-filled fallback EnvData (iblIntensity 0) instead of the live
            // one, so the capture faces read no environment radiance and cannot
            // feed the cube they are baking back into themselves. EnvData is a
            // single per-frame ring element shared by every pass, so this must
            // be a SEPARATE buffer, not a re-upload — the last upload would win
            // for all passes. The cubes still bind to satisfy the descriptor
            // layout; iblIntensity 0 zeroes their contribution.
            const BufferHandle envData = m_WorldPassExcludeEnvironment
                                             ? m_FallbackBuffers[HashStringId("Env")]
                                             : ibl->UploadEnvData(m_Device);

            UpsertPassTexture(resources, HashStringId("ge_irradianceCube"), ibl->GetIrradianceCube(), ibl->GetCubeSampler());
            UpsertPassTexture(resources, HashStringId("ge_prefilterCube"), ibl->GetPrefilterCube(), ibl->GetCubeSampler());
            UpsertPassTexture(resources, HashStringId("ge_brdfLUT"), ibl->GetBrdfLut(), ibl->GetLutSampler());
            // Compat-profile spellings: ibl.glsl's compat arm declares the trio
            // as separate images over one standalone sampler (WebGPU's
            // per-stage sampler budget). Registered unconditionally — the
            // binder resolves by reflected name, so the unused spelling is
            // never consumed.
            UpsertPassTexture(resources, HashStringId("ge_irradianceCubeTex"), ibl->GetIrradianceCube(), ibl->GetCubeSampler());
            UpsertPassTexture(resources, HashStringId("ge_prefilterCubeTex"), ibl->GetPrefilterCube(), ibl->GetCubeSampler());
            UpsertPassTexture(resources, HashStringId("ge_brdfLUTTex"), ibl->GetBrdfLut(), ibl->GetCubeSampler());
            UpsertPassTexture(resources, HashStringId("ge_iblSampler"), ibl->GetBrdfLut(), ibl->GetCubeSampler());
            UpsertPassBuffer(resources, HashStringId("Env"), envData);
        }
    }

    // DDGI: bind the engine-shared probe atlas + volume UBO by their
    // reflected GLSL names (Includes/ddgi_probes.glsl). Bound only on
    // DDGI-keyword passes (set per-view when a DDGIVolume resolved and
    // converged for the view's world — WorldRenderNode.cpp), so non-DDGI
    // variants never declare or expect b29-b32. Fallback texture is the 1x1
    // BLACK texture (same choice GTAO makes) — harmless even if a variant's
    // keyword and the feature's readiness briefly disagree, since
    // UploadVolumeData's own "enabled" flag (Params1.x) is the real gate
    // Includes/ibl.glsl checks before sampling it. The depth atlas (M3,
    // Chebyshev visibility) shares the same fallback/readiness logic as the
    // irradiance atlas — both are only ever valid or invalid together, since
    // EnsureGpuResources allocates them in the same pass.
    if (HasKeyword(passKeywords, MaterialKeyword::DDGI))
    {
        if (auto* ddgi = GetFeature<DDGIProbeFeature>(); ddgi && ddgi->IsInitialized())
        {
            const BufferHandle volumeData = ddgi->UploadVolumeData(m_Device);
            TextureHandle atlas = m_Textures->GetDefaultBlackTexture();
            TextureHandle depthAtlas = m_Textures->GetDefaultBlackTexture();
            SamplerHandle atlasSampler = ddgi->GetAtlasSampler();
            if (ddgi->GetIrradianceAtlas().IsValid() && atlasSampler.IsValid())
            {
                atlas = ddgi->GetIrradianceAtlas();
                depthAtlas = ddgi->GetDepthAtlas().IsValid() ? ddgi->GetDepthAtlas() : depthAtlas;
            }
            else
                atlasSampler = m_Textures->GetSampler(Rendering::SamplerPreset::LinearClamp);
            UpsertPassTexture(resources, HashStringId("ge_ddgiIrradianceAtlas"), atlas, atlasSampler);
            UpsertPassTexture(resources, HashStringId("ge_ddgiDepthAtlas"), depthAtlas, atlasSampler);
            // Reflected bindings resolve by the UBO's INSTANCE name (e.g.
            // "Env" for `uniform EnvDataUBO { ... } Env;` above), not its
            // block type name — MaterialBinder.cpp keys off b.Name, which
            // SPIRV-Reflect surfaces as the instance name. ddgi_probes.glsl
            // declares `uniform DDGIVolumeData { ... } DDGIVolume;` — the
            // reflected name is "DDGIVolume".
            UpsertPassBuffer(resources, HashStringId("DDGIVolume"), volumeData);
            // Unconditional: an unbound storage buffer is not a dimmer frame,
            // it is MaterialBinder dropping every draw in the world pass.
            // GetProbeStateBinding always yields a bindable buffer.
            const auto probeState = ddgi->GetProbeStateBinding();
            UpsertPassBuffer(resources, HashStringId("DDGIProbeStateRO"), probeState.Buffer, 0, probeState.Bytes);

            // M5 fine cascade (C1) — same fallback contract as C0 above: the
            // keyword's descriptor layout always grows these four bindings
            // (b33-36), so a valid-but-zero-weighted UBO/black-texture set
            // must always be supplied regardless of whether EnableFineCascade
            // is on, or a variant/feature-readiness mismatch would leave an
            // unbound descriptor.
            const BufferHandle volumeDataFine = ddgi->UploadVolumeDataFine(m_Device);
            TextureHandle atlasFine = m_Textures->GetDefaultBlackTexture();
            TextureHandle depthAtlasFine = m_Textures->GetDefaultBlackTexture();
            SamplerHandle atlasSamplerFine = ddgi->GetAtlasSampler();
            if (ddgi->GetIrradianceAtlasFine().IsValid() && atlasSamplerFine.IsValid())
            {
                atlasFine = ddgi->GetIrradianceAtlasFine();
                depthAtlasFine = ddgi->GetDepthAtlasFine().IsValid() ? ddgi->GetDepthAtlasFine() : depthAtlasFine;
            }
            else
                atlasSamplerFine = m_Textures->GetSampler(Rendering::SamplerPreset::LinearClamp);
            UpsertPassTexture(resources, HashStringId("ge_ddgiIrradianceAtlasFine"), atlasFine, atlasSamplerFine);
            // Same instance-vs-block-name fix as C0 above — ddgi_probes.glsl
            // declares `uniform DDGIVolumeDataFine { ... } DDGIVolumeFine;`.
            UpsertPassBuffer(resources, HashStringId("DDGIVolumeFine"), volumeDataFine);
            UpsertPassTexture(resources, HashStringId("ge_ddgiDepthAtlasFine"), depthAtlasFine, atlasSamplerFine);
            // C1's grid is only allocated while EnableFineCascade is on, but
            // b36 is declared either way — same unconditional bind as C0.
            const auto probeStateFine = ddgi->GetProbeStateBindingFine();
            UpsertPassBuffer(resources, HashStringId("DDGIProbeStateFineRO"), probeStateFine.Buffer, 0, probeStateFine.Bytes);

            // Reflection lobes (C0 at b37/b38, C1 at b39/b40) — same fallback
            // contract: the keyword's descriptor layout always declares all
            // four, so a variant/feature-readiness mismatch must still see a
            // bound (black) texture. EnableGlossy's real gate is each
            // cascade UBO's Params1.z.
            const SamplerHandle reflectionFallbackSampler =
                m_Textures->GetSampler(Rendering::SamplerPreset::LinearClamp);
            const SamplerHandle ddgiAtlasSampler = ddgi->GetAtlasSampler();

            TextureHandle roughAtlas = m_Textures->GetDefaultBlackTexture();
            SamplerHandle roughAtlasSampler = ddgiAtlasSampler;
            if (ddgi->GetRoughAtlas().IsValid() && ddgiAtlasSampler.IsValid())
                roughAtlas = ddgi->GetRoughAtlas();
            else
                roughAtlasSampler = reflectionFallbackSampler;
            UpsertPassTexture(resources, HashStringId("ge_ddgiRoughAtlas"), roughAtlas, roughAtlasSampler);

            TextureHandle glossyAtlas = m_Textures->GetDefaultBlackTexture();
            SamplerHandle glossyAtlasSampler = ddgiAtlasSampler;
            if (ddgi->GetGlossyAtlas().IsValid() && ddgiAtlasSampler.IsValid())
                glossyAtlas = ddgi->GetGlossyAtlas();
            else
                glossyAtlasSampler = reflectionFallbackSampler;
            UpsertPassTexture(resources, HashStringId("ge_ddgiGlossyAtlas"), glossyAtlas, glossyAtlasSampler);

            TextureHandle roughAtlasFine = m_Textures->GetDefaultBlackTexture();
            SamplerHandle roughAtlasFineSampler = ddgiAtlasSampler;
            if (ddgi->GetRoughAtlasFine().IsValid() && ddgiAtlasSampler.IsValid())
                roughAtlasFine = ddgi->GetRoughAtlasFine();
            else
                roughAtlasFineSampler = reflectionFallbackSampler;
            UpsertPassTexture(resources, HashStringId("ge_ddgiRoughAtlasFine"), roughAtlasFine, roughAtlasFineSampler);

            TextureHandle glossyAtlasFine = m_Textures->GetDefaultBlackTexture();
            SamplerHandle glossyAtlasFineSampler = ddgiAtlasSampler;
            if (ddgi->GetGlossyAtlasFine().IsValid() && ddgiAtlasSampler.IsValid())
                glossyAtlasFine = ddgi->GetGlossyAtlasFine();
            else
                glossyAtlasFineSampler = reflectionFallbackSampler;
            UpsertPassTexture(resources, HashStringId("ge_ddgiGlossyAtlasFine"), glossyAtlasFine, glossyAtlasFineSampler);

            // The view's resolve outputs. The DDGI layout declares all three, so an incomplete set binds black;
            // the uParams2.w flag, not the binding, decides whether the shader reads them.
            TextureHandle resolveRough = m_Textures->GetDefaultBlackTexture();
            TextureHandle resolveGlossy = m_Textures->GetDefaultBlackTexture();
            TextureHandle resolveIrradiance = m_Textures->GetDefaultBlackTexture();
            if (targets && targets->HasDDGIResolve())
            {
                const TextureHandle roughPhys = frame.PhysicalTexture(targets->DDGIResolveRough);
                const TextureHandle glossyPhys = frame.PhysicalTexture(targets->DDGIResolveGlossy);
                const TextureHandle irrPhys =
                    frame.PhysicalTexture(targets->DDGIResolveIrradiance);
                if (roughPhys.IsValid() && glossyPhys.IsValid() && irrPhys.IsValid())
                {
                    resolveRough = roughPhys;
                    resolveGlossy = glossyPhys;
                    resolveIrradiance = irrPhys;
                }
            }
            UpsertPassTexture(resources, HashStringId("ge_ddgiResolveRough"), resolveRough,
                       reflectionFallbackSampler);
            UpsertPassTexture(resources, HashStringId("ge_ddgiResolveGlossy"), resolveGlossy,
                       reflectionFallbackSampler);
            UpsertPassTexture(resources, HashStringId("ge_ddgiResolveIrradiance"), resolveIrradiance,
                       reflectionFallbackSampler);
            // Compat spellings: the WebGPU profile declares these as separate texture2D
            // images over the shared ge_iblSampler (ibl.glsl), so their reflected names carry
            // the Tex suffix. Both spellings are registered; the binder writes only the one the
            // active variant declares, exactly as the IBL trio does above.
            UpsertPassTexture(resources, HashStringId("ge_ddgiResolveRoughTex"), resolveRough,
                       reflectionFallbackSampler);
            UpsertPassTexture(resources, HashStringId("ge_ddgiResolveGlossyTex"), resolveGlossy,
                       reflectionFallbackSampler);
            UpsertPassTexture(resources, HashStringId("ge_ddgiResolveIrradianceTex"), resolveIrradiance,
                       reflectionFallbackSampler);
        }
    }

    assert(FrameSlotsHaveTheirKeywords(resources, passKeywords) &&
           "a kFrameSlotKeywords slot was written on a pass without its keyword: fix the table");
    return resources;
}

bool RenderServices::HasTransmissionInView(ViewId viewId) const
{
    return !m_WorldDrawBuilder.GetBatchKeys(viewId, WorldDrawBuilder::KeySpan::Transmissive).empty();
}

bool RenderServices::HasTransmissiveCasterInView(ViewId viewId) const
{
    return m_WorldDrawBuilder.HasTransmissiveCasterSubmissions(viewId);
}

SceneColorGrab& RenderServices::GetOrCreateTransmissionSceneGrab()
{
    if (!m_TransmissionSceneGrab)
        m_TransmissionSceneGrab =
            std::make_unique<SceneColorGrab>("Transmission_SceneGrab");
    return *m_TransmissionSceneGrab;
}

namespace
{
// The first word of a world pass name's key in m_WorldPassNames: the slice in bits 8..15, the flags in bits 2..4 and
// the kind in bits 0..1. The fields do not overlap.
constexpr uint64_t kWorldPassNameSliceShift = 8;
constexpr uint64_t kWorldPassNameRecoverBit = 1u << 2;
constexpr uint64_t kWorldPassNameNonOccludingBit = 1u << 3;
constexpr uint64_t kWorldPassNameTransmissiveOnlyBit = 1u << 4;
constexpr uint64_t kWorldPassNamePyramidDepthBit = 1u << 5;
// The second word of a forward pass name's key in m_ForwardPassNames: the pass or its color resolve.
constexpr uint64_t kForwardPassNameWord = 0;
constexpr uint64_t kForwardColorResolveNameWord = 1;
} // namespace

void RenderServices::BuildWorldPassName(std::string& name, const ViewDesc& view, const WorldPassNameVariant& variant)
{
    name = variant.IsTransmissiveOnly ? "Transmissive" : "";
    name += variant.Kind == WorldPassNameKind::DepthPrepass ? "DepthPrepass[" : "RenderEntities[";
    name += view.debugName && view.debugName[0] != '\0' ? view.debugName : "View";
    name += "#" + std::to_string(static_cast<uint32_t>(view.id)) + "]";
    if (variant.SliceCascadeIndex != Rendering::GPUDrawStreamBuilder::kCascadeIndexNone)
        name += ".Slice" + std::to_string(static_cast<uint32_t>(variant.SliceCascadeIndex));
    if (variant.IsRecover)
        name += "B";
    if (variant.IsNonOccluding)
        name += "NonOccluding";
    if (variant.IsPyramidDepth)
        name += "InPyramid";
    if (variant.Kind == WorldPassNameKind::ColorResolve)
        name += ".ColorResolve";
}

const std::string& RenderServices::WorldPassName(const ViewDesc& view, const WorldPassNameVariant& variant)
{
    static_assert(static_cast<uint64_t>(WorldPassNameKind::Count) <= kWorldPassNameRecoverBit,
                  "the key of a kept world pass name holds the WorldPassNameKind in bits 0..1: a fifth kind needs a "
                  "wider kind field, and the flags and the slice move up");
    const uint64_t key = (static_cast<uint64_t>(variant.SliceCascadeIndex) << kWorldPassNameSliceShift) |
                         (variant.IsRecover ? kWorldPassNameRecoverBit : 0u) |
                         (variant.IsNonOccluding ? kWorldPassNameNonOccludingBit : 0u) |
                         (variant.IsTransmissiveOnly ? kWorldPassNameTransmissiveOnlyBit : 0u) |
                         (variant.IsPyramidDepth ? kWorldPassNamePyramidDepthBit : 0u) |
                         static_cast<uint64_t>(variant.Kind);
    return m_WorldPassNames.GetOrBuild(view.id, {key, 0},
                                       [&view, &variant](std::string& name) { BuildWorldPassName(name, view, variant); });
}

namespace
{
// Another emit may replace this view's commands before execution. Each pass keeps its own copy for the frame.
std::span<const DrawCommand> CopyCommandsForPass(RenderGraph::RGFrame& frame, std::span<const DrawCommand> commands)
{
    if (commands.empty())
        return {};
    const auto copy = frame.AllocateArrayForOverwrite<DrawCommand>(commands.size());
    std::copy(commands.begin(), commands.end(), copy.begin());
    return copy;
}

// Writes "<passName>[<view>#<id>]" into the empty `name`.
void BuildForwardPassName(std::string& name, const ViewDesc& view, std::string_view passName)
{
    name = passName;
    name += "[";
    name += view.debugName && view.debugName[0] != '\0' ? view.debugName : "View";
    name += "#" + std::to_string(static_cast<uint32_t>(view.id)) + "]";
}
} // namespace

RenderServices::ForwardPassNames RenderServices::KeptForwardPassNames(const ViewDesc& view, std::string_view passName)
{
    const StringId passNameId = HashStringId(passName);
    const std::string& pass = m_ForwardPassNames.GetOrBuild(
        view.id, {passNameId, kForwardPassNameWord},
        [&view, passName](std::string& name) { BuildForwardPassName(name, view, passName); });
    const std::string& colorResolve = m_ForwardPassNames.GetOrBuild(
        view.id, {passNameId, kForwardColorResolveNameWord},
        [&pass](std::string& name) { name = pass + ".ColorResolve"; });
    return {pass, colorResolve};
}

void RenderServices::ReleaseWorldPassNames(ViewId viewId)
{
    m_WorldPassNames.EraseView(viewId);
    m_ForwardPassNames.EraseView(viewId);
}

RenderServices::WorldPassRG RenderServices::AddWorldPassForView(
    Rendering::RenderGraph::RGFrame& frame, ViewId viewId,
    const WorldPassTargetsRG& targets, MaterialKeyword passKeywords, WorldPassDrawScope scope,
    uint8_t sliceCascadeIndex)
{
    namespace RenderGraph = Rendering::RenderGraph;

    WorldPassRG result{};

    const ViewDesc* view = nullptr;
    for (const auto& v : m_ViewRegistry.GetViews())
    {
        if (v.id == viewId)
        {
            view = &v;
            break;
        }
    }
    if (!view)
        return result;

    // The old activation predicate, evaluated at declaration: not declared =
    // not compiled. (The render-layer/external-request term is the
    // slice-4 spine's job — calling this function IS the request.)
    const bool hasTargets = targets.Color.IsValid() || targets.Depth.IsValid();
    const bool anyClearRequested =
        view->targets.clearColor || view->targets.clearDepth || view->targets.clearStencil;
    if (!hasTargets ||
        (!anyClearRequested && m_WorldDrawBuilder.GetBatchKeys(viewId).empty() &&
         !HasForwardCommands(viewId)))
        return result;

    WorldPassNameVariant nameVariant{};
    nameVariant.IsTransmissiveOnly = scope == WorldPassDrawScope::TransmissiveOnly;
    nameVariant.SliceCascadeIndex = sliceCascadeIndex;
    const std::string& passName = WorldPassName(*view, nameVariant);

    // Shadow array: CONSUME-only — the SAME resource id the cascade arm
    // imported and attached earlier this frame (contract order), so the Read
    // below chains from the depth writes. The world never CREATES the array:
    // ImportShadowMapArrayRG allocates ~Resolution²×cascades of D32 from the
    // pool, and a pipeline with no cascade producer (shadowless blueprint
    // with shadow-capable materials, keyword-less thumbnails) must not pay
    // that for an array nothing ever writes — with no producer this frame
    // the world binds the dummy, exactly like a keyword-less view.
    const bool wantsShadows =
        Rendering::HasKeyword(passKeywords, Rendering::MaterialKeyword::Shadows);
    auto& vfr = ViewFrameRGFor(frame, viewId);
    const RenderGraph::RGTexture shadowArr =
        (wantsShadows && vfr.ShadowMapArray.IsValid()) ? vfr.ShadowMapArray : RenderGraph::RGTexture{};

    // IBL bake outputs: import the engine-shared cubes the keyword-IBL world draw
    // samples. Dedup-by-handle lands these on the SAME ids the IBLGen bake's writes
    // produced, so the setup-lambda Read below forms the bake->world
    // StorageWrite->Sampled edge and orders the bake before this view's world pass.
    // Imported here even on PCSS/keyword-less-IBL? No — only when IBL is requested,
    // mirroring the binding gate in BuildPassResourcesRG.
    if (Rendering::HasKeyword(passKeywords, Rendering::MaterialKeyword::IBL))
    {
        if (auto* ibl = GetFeature<ImageBasedLightingFeature>();
            ibl && ibl->IsInitialized() && !vfr.IblIrradiance.IsValid())
        {
            vfr.IblIrradiance = frame.ImportExternalTexture(
                "IBL_Irradiance", ibl->GetIrradianceCube(), Rendering::ResourceState::ShaderResource,
                Rendering::TextureFormat::R16G16B16A16_FLOAT, 1,
                ImageBasedLightingFeature::kNumCaptureFaces);
            vfr.IblPrefilter = frame.ImportExternalTexture(
                "IBL_Prefilter", ibl->GetPrefilterCube(), Rendering::ResourceState::ShaderResource,
                Rendering::TextureFormat::R16G16B16A16_FLOAT, ibl->GetPrefilterMipCount(),
                ImageBasedLightingFeature::kNumCaptureFaces);
            vfr.IblBrdfLut = frame.ImportExternalTexture(
                "IBL_BrdfLut", ibl->GetBrdfLut(), Rendering::ResourceState::ShaderResource,
                Rendering::TextureFormat{}, 1, 1);
        }
    }

    // Arms the misorder tripwire: producers after this point derive WAR.
    vfr.WorldDeclared = true;

    // Depth-clear suppression + read-only depth: the RenderGraph prepass is declared
    // only when it runs and always clears, so the old prepassWillExecute
    // dance collapses to the per-frame record. Texture IDENTITY, not a bool:
    // a prepass that ran on an override depth didn't write THIS depth, and
    // suppressing the clear would depth-test against stale content.
    const bool hasDepthPrepass = vfr.DepthPrepassDepth.IsValid() && targets.Depth.IsValid() &&
                                 vfr.DepthPrepassDepth.Id == targets.Depth.Id;
    // The transmissive pass composites over an already-rasterized opaque scene and attaches that
    // scene's depth read-only: clearing it would both discard depth later passes still read and
    // leave the glass testing against a cleared buffer. Independent of the prepass, whose absence
    // would otherwise let the view's clearDepth through on a pass that only ever loads.
    const bool suppressDepthClear = hasDepthPrepass || scope == WorldPassDrawScope::TransmissiveOnly;
    const bool needsClear = view->targets.clearColor ||
                            (view->targets.clearDepth && !suppressDepthClear) ||
                            view->targets.clearStencil;
    const auto entityBatchKeys = m_WorldDrawBuilder.GetBatchKeys(viewId);
    if (scope != WorldPassDrawScope::TransmissiveOnly && !entityBatchKeys.empty() &&
        !MeshPoolGroupSpanForDraws().empty())
    {
        const auto keys = WorldForwardPassKeys(m_WorldDrawBuilder, viewId, true,
                                               scope != WorldPassDrawScope::OpaqueOnly, IsSortedTransparentActive(viewId));
        ForwardDrawGroups::Prepare(m_WorldDrawBuilder, viewId, m_MeshPoolGroups, keys);
    }

    // The prepass wrote this view's opaque depth, Mask coverage included (its alpha-tested heads run
    // the colour pass's own cutoff), and the depth of every forward draw whose producer emitted its
    // head there (ForwardDrawDepth::Prepass, or PrepassNonOccluding through the non-occluding prepass
    // after DepthResolve), so the world pass only tests against it. A forward
    // draw that writes its own depth (ForwardDrawDepth::ColourPass) keeps it writable.
    const ViewRegistry::PerViewResources* forwardView = m_ViewRegistry.FindPerView(viewId);
    bool depthReadOnly =
        WorldPassDepthReadOnly(hasDepthPrepass, forwardView ? forwardView->ForwardDrawsWritingDepth : 0u);
    // The transmissive pass never writes depth: glass composites over the lit opaque scene
    // and only depth-tests (ReadOnly) against the opaque depth — single-layer, order-independent.
    if (scope == WorldPassDrawScope::TransmissiveOnly)
        depthReadOnly = true;

    // A parallax material's colour draw reads the relief depth the prepass wrote, from the depth it
    // attaches read-only (ge_prepassDepth), and rebuilds the hit instead of marching again. The read is
    // declared only when such a draw is in view. Only a key of the FragmentDepth span writes relief depth.
    const ReliefDepthSource reliefDepthSource = WorldPassReliefDepthSource(
        hasDepthPrepass, depthReadOnly && scope != WorldPassDrawScope::TransmissiveOnly,
        targets.Depth.IsValid() ? frame.Graph().ResourceDesc(targets.Depth.Id).SampleCount : 1u);
    const std::span<const WorldDrawBuilder::BatchKey> fragmentDepthKeys =
        m_WorldDrawBuilder.GetBatchKeys(viewId, WorldDrawBuilder::KeySpan::FragmentDepth);
    const bool readsReliefDepth =
        (reliefDepthSource == ReliefDepthSource::PrepassReadable ||
         reliefDepthSource == ReliefDepthSource::PrepassReadableMultisample) &&
        std::any_of(fragmentDepthKeys.begin(), fragmentDepthKeys.end(),
                    [reliefDepthSource](const WorldDrawBuilder::BatchKey& key)
                    { return ColorDrawReadsPrepassReliefDepth(key, reliefDepthSource); });

    const bool colorAlreadyInit = m_ViewRegistry.IsViewSkyBackdropScheduled(viewId);

    // MSAA resolve three-way, decided from declared descs (old: TryGetTextureDesc).
    bool canResolveColor = false;
    bool collapseToResolve = false;
    if (targets.Color.IsValid() && targets.Resolve.IsValid() &&
        targets.Resolve.Id != targets.Color.Id)
    {
        const auto& colorDesc = frame.Graph().ResourceDesc(targets.Color.Id);
        const auto& resolveDesc = frame.Graph().ResourceDesc(targets.Resolve.Id);
        if (resolveDesc.SampleCount == 1u)
        {
            if (colorDesc.SampleCount > 1u)
            {
                // A resolve target of another format is the wrong target for
                // this color: render to the MSAA color only rather than
                // resolve into it.
                if (Rendering::Passes::CanResolveMsaaColor(
                        static_cast<Rendering::TextureFormat>(colorDesc.Format), colorDesc.SampleCount,
                        static_cast<Rendering::TextureFormat>(resolveDesc.Format), resolveDesc.SampleCount))
                    canResolveColor = true;
                else
                {
                    static std::atomic<int> sFmtWarnBudget{8};
                    if (sFmtWarnBudget.fetch_sub(1, std::memory_order_relaxed) > 0)
                        Logger::Log::Warning(
                            "RenderServices WorldView.Color (RenderGraph): skipping MSAA resolve -- "
                            "color fmt {} vs resolve fmt {}",
                            colorDesc.Format, resolveDesc.Format);
                }
            }
            else if (targets.ResolveFromPipeline)
            {
                // MSAA off: render straight into the pipeline's resolve target
                // so the post-FX chain never samples an uninitialized texture.
                collapseToResolve = true;
            }
        }
    }
    result.EffectiveColor = (canResolveColor || collapseToResolve) ? targets.Resolve
                                                                   : targets.Color;

    // Viewport snapshot at declaration (old: exec-time GetTextureSize).
    uint32_t viewportW = 0;
    uint32_t viewportH = 0;
    {
        const RenderGraph::RGTexture vpTex = targets.Resolve.IsValid() ? targets.Resolve : targets.Color;
        if (vpTex.IsValid())
        {
            const auto& d = frame.Graph().ResourceDesc(vpTex.Id);
            viewportW = d.Width;
            viewportH = d.Height;
        }
    }
    // Publish the view's render-target height for the SSE-budget LOD scale
    // (read at next frame's scatter registration; see PerViewResources).
    if (viewportH != 0u)
        m_ViewRegistry.PerView(viewId).WorldViewportHeight = viewportH;
    // Sample count of the world pass's color attachment; 0 until the view's first world pass.
    // RecordPausedViewWarmKeys reads it as "the view drew".
    if (targets.Color.IsValid())
        m_ViewRegistry.PerView(viewId).WorldColorSampleCount =
            frame.Graph().ResourceDesc(targets.Color.Id).SampleCount;
    // And the formats it draws with, for the forward producers that request a pipeline's build
    // at next frame's emit (PerViewResources::WorldColorFormatKey).
    const std::optional<Rendering::PipelineFormatKey> passFormats =
        WorldColorFormatKey(frame, targets, collapseToResolve);
    if (scope != WorldPassDrawScope::TransmissiveOnly)
    {
        if (passFormats)
            m_ViewRegistry.PerView(viewId).WorldColorFormatKey = *passFormats;
        m_ViewRegistry.PerView(viewId).WorldReliefDepthSource = reliefDepthSource;
    }

    // Camera UBO: upload-ring alloc written NOW. Clear-only frames still get
    // valid camera data — the old arm wrote before its draw guard for the
    // same reason. Raster domain: TAA views rasterize with the jittered
    // projection (no-op when TAA is off).
    auto cam = frame.AllocUpload<CameraData>();
    if (cam.Valid())
        *cam.Ptr = m_ViewRegistry.ResolveJitteredCameraData(viewId, frame.FrameIndex(),
                                                            viewportW, viewportH);

    const ResolvedShadowSettings& worldShadowSettings = GetWorldShadowSettings(view->worldId);
    // The ray-traced mask (DirectionalShadowMode::RayTraced) replaces the directional shadow
    // factor's source for opaque world passes. It reads single-sample prepass-written depth only:
    // without a prepass the depth is unwritten until the world pass itself rasterizes, and the
    // mask would trace clears. It unprojects with the same jittered camera the prepass rasterized
    // with (exact reconstruction under TAA; no-op when TAA is off).
    if (m_RTShadowMask)
        passKeywords = m_RTShadowMask->ContributeWorldPass(
            *this, frame, viewId, targets.DepthResolved.IsValid() ? targets.DepthResolved : targets.Depth,
            cam.Valid() ? cam.Ptr : nullptr, vfr.DepthPrepassDepth.IsValid(),
            scope == WorldPassDrawScope::TransmissiveOnly, vfr.RTShadowMask, passKeywords);

    const ScreenSpaceShadowView contactView{
        static_cast<uint32_t>(viewId), view->worldId,
        targets.OccluderDepthResolved.IsValid() ? targets.OccluderDepthResolved
        : targets.DepthResolved.IsValid()       ? targets.DepthResolved
                                                : targets.Depth,
        cam.Valid() ? cam.Ptr : nullptr, worldShadowSettings,
        vfr.DepthPrepassDepth.IsValid(),
        scope == WorldPassDrawScope::TransmissiveOnly, vfr.RTShadowMask.IsValid()};
    passKeywords = ContributeScreenSpaceShadows(
        *this, frame, contactView, m_ScreenSpaceShadows, vfr.ScreenSpaceShadowMask, passKeywords);

    // MaterialKeyword::LodCrossfade is deliberately NOT set here. It is a
    // per-SEGMENT property (BatchDrawRange::Segments) selected by the entity
    // recorders for tail draws only, because the dither's `discard` forfeits
    // early-Z on every draw it is compiled into and only tail records carry a
    // fade code. Setting it view-wide would put that discard into every head
    // draw and every forward contributor — terrain, grass and ocean take the
    // full GetWorldPassKeywords set and have no mesh LOD chain to fade. The
    // depth prepass reaches the same conclusion independently: its entity heads
    // start from kEntityDepthPassKeywords and add LodCrossfade per tail segment
    // (DepthDrawRecorder), so its dither and this pass's are the same test on
    // the same records.

    // Keep the recorded keywords current in both arms: the depth-pass keyword
    // narrowing reads them, and so does the blueprint-raced fallback in
    // ResolveWorldPassKeywordsForPrewarm. External callers (thumbnails) pass
    // None, which leaves the recorded value unchanged.
    if (passKeywords != Rendering::MaterialKeyword::None)
        m_ViewRegistry.PerView(viewId).WorldPassKeywords = passKeywords;
    if (scope != WorldPassDrawScope::TransmissiveOnly)
        m_ViewRegistry.PerView(viewId).DeclaredWorldPassKeywords = passKeywords;
    else if (passFormats)
        m_ViewRegistry.PerView(viewId).TransmissivePassKey = {*passFormats, passKeywords};

    // Decided before either pass records, against the prepass's own depth, formats and entity depth keywords. The
    // transmissive pass draws only glass, which the prepass does not draw. The pass records from an arena copy of the
    // view's kept set (PrepassTestedHeadSet).
    std::span<const uint64_t> prepassTestedHeads;
    if (hasDepthPrepass && scope != WorldPassDrawScope::TransmissiveOnly && !entityBatchKeys.empty())
    {
        const RenderGraph::RGResourceDesc& depthDesc = frame.Graph().ResourceDesc(targets.Depth.Id);
        if (const std::optional<Rendering::PipelineFormatKey> prepassFormats = CameraPrepassFormatKey(
                static_cast<Rendering::TextureFormat>(depthDesc.Format), depthDesc.SampleCount))
        {
            const PrepassTestedHeadInputs inputs{
                .Source = reliefDepthSource,
                .PrepassFormats = *prepassFormats,
                .Winding = m_FrontFace,
                .PipelineReadinessEpoch = m_MaterialSystem.PipelineReadinessEpoch(),
                .PipelineCacheEpoch = m_Device ? m_Device->GetPipelineCache().GetCacheEpoch() : 0u,
                .MaterialDefinitionEpoch = m_MaterialSystem.MaterialDefinitionEpoch(),
                .DrawnStateGeneration = m_MaterialSystem.DrawnStateGeneration(),
                .MeshContentRevision = GetMeshGPURegistry().GetContentRevision()};
            const std::span<const uint64_t> heads = m_ViewRegistry.PerView(viewId).PrepassTestedHeads.Resolve(
                entityBatchKeys, inputs, GetMeshGPURegistry(), m_MaterialSystem.Variants());
            if (!heads.empty())
            {
                const std::span<uint64_t> copy = frame.AllocateArrayForOverwrite<uint64_t>(heads.size());
                std::copy(heads.begin(), heads.end(), copy.begin());
                prepassTestedHeads = copy;
            }
        }
    }

    // Coverage census (GE_PROP_CENSUS; throttled). Declaration-time: extraction
    // is complete and this pass's scatter snapshot was captured from the same
    // CPU instance state. Skipped for the transmissive re-entry so each view
    // logs once.
    if (PropCensusEnabled() && scope == WorldPassDrawScope::All &&
        cam.Valid() && m_Device != nullptr && (m_Device->GetFrameIndex() % 120u) == 0u)
    {
        if (const Rendering::GPUScene* censusScene = GetGPUScene())
            LogPropCoverageCensus(*censusScene, *cam.Ptr, static_cast<uint32_t>(viewId),
                                  viewportW, viewportH, WorldKeyForView(viewId));
    }

    const ViewLetterbox letterbox = m_ViewRegistry.GetViewLetterbox(viewId);
    // Planar-reflection winding fix: a mirror-matrix view flips triangle winding,
    // so flip the viewport Y to re-invert it (front face stays correct). See
    // SetViewWorldPassFlipY. The sampler flips V to compensate the image flip.
    const bool flipViewportY = m_ViewRegistry.GetViewWorldPassFlipY(viewId);

    ResolvedPassResources resources =
        BuildPassResourcesRG(frame, viewId, passKeywords, &targets, cam.Buffer, cam.Offset);
    const DDGIProbeFeature::GatherReadsRG ddgiReads =
        ImportDdgiGatherReads(frame, GetFeature<DDGIProbeFeature>(), passKeywords);
    // ge_prepassDepth is the depth attachment itself, which a multisampled view allocates per frame:
    // resolved to its physical texture at record time, below.
    const RenderGraph::RGTexture prepassDepth = readsReliefDepth ? targets.Depth : RenderGraph::RGTexture{};
    const SamplerHandle prepassDepthSampler = m_Textures->GetSampler(Rendering::SamplerPreset::PointClamp);
    const RenderGraph::RGTexture volumetricFog =
        HasKeyword(passKeywords, MaterialKeyword::VolumetricFog) ? targets.VolumetricFog : RenderGraph::RGTexture{};
    const SamplerHandle volumetricFogSampler = m_Textures->GetSampler(Rendering::SamplerPreset::LinearClamp);

    // Snapshot the view's forward-contributor commands AT DECLARATION: the
    // stream is per view and REPLACED by every emit, so a second pass declared
    // on the same view this frame (a probe's next cube face) would otherwise
    // hand this pass the later face's commands at exec.
    const auto fwdCommands = CopyCommandsForPass(frame, GetForwardCommands(viewId));

    // The pass also draws what phase B of the occlusion cull recovered this frame.
    using SlicePhase = Rendering::GPUDrawStreamBuilder::SlicePhase;
    const bool drawsRecoveredSlice =
        sliceCascadeIndex == Rendering::GPUDrawStreamBuilder::kCascadeIndexNone && m_DrawStreamBuilder &&
        m_DrawStreamBuilder->HasPublishedRangesForPhase(static_cast<uint32_t>(viewId), sliceCascadeIndex, SlicePhase::B);

    // About how many draws the exec records: each draw group or key in each slice, and the contributors.
    const std::span<const WorldDrawBuilder::BatchKey> passKeys = WorldForwardPassKeys(
        m_WorldDrawBuilder, viewId, scope != WorldPassDrawScope::TransmissiveOnly,
        scope != WorldPassDrawScope::OpaqueOnly, IsSortedTransparentActive(viewId));
    const size_t entityDraws =
        ForwardDrawGroups::Find(m_WorldDrawBuilder, viewId, m_MeshPoolGroups, passKeys).value_or(passKeys).size();
    const size_t contributorDraws = scope != WorldPassDrawScope::TransmissiveOnly ? fwdCommands.size() : 0u;
    const uint32_t drawCount =
        static_cast<uint32_t>(entityDraws * (drawsRecoveredSlice ? 2u : 1u) + contributorDraws);

    result.Pass = frame.AddPass(
        passName.c_str(), Rendering::PassPhase::kWorldRender,
        [&](RenderGraph::RGPassBuilder& p)
        {
            // The world pass exec sets its own viewport, scissor and per-draw binds, so it may record
            // on a job worker.
            p.AllowRecordOnWorker(drawCount);
            // Slice-3 contract reads. SkinPaletteAtlas is the compute→VS
            // barrier (the VS binds it descriptor-direct, so only this
            // declared read orders skinning). DrawStreamOrdering is the
            // bucketer's ordering proxy: the Read must be recorded AFTER its
            // Write or the edge derives WAR and draws consume frame N−1 slots.
            if (m_FrameRG.For.IsFor(frame) && m_FrameRG.SkinPaletteAtlas.IsValid())
                p.Read(m_FrameRG.SkinPaletteAtlas);
            else if (m_GPUAnimDataStore.GetInstanceCount() != 0)
                Logger::Log::Error(
                    "[RenderGraph] AddWorldPassForView(view {}): skinned instances pending but no "
                    "SkinPaletteAtlas value is published — declare "
                    "ScheduleGpuSkinningAndRetarget(frame) BEFORE the world pass",
                    viewId);
            if (m_FrameRG.For.IsFor(frame) && m_FrameRG.DrawStreamOrdering.IsValid())
                p.Read(m_FrameRG.DrawStreamOrdering, RenderGraph::RGBufferRead::Indirect);
            else if (m_DrawStreamBuilder && m_DrawStreamBuilder->GetPendingSliceCount() != 0)
                Logger::Log::Error(
                    "[RenderGraph] AddWorldPassForView(view {}): buckets are registered but no "
                    "DrawStreamOrdering value is published — declare "
                    "ScheduleWorldBucketerDispatches(frame) BEFORE the world pass",
                    viewId);

            if (shadowArr.IsValid())
                p.Read(shadowArr, RenderGraph::RGTextureRead::Sampled);
            // PCSS min/max pyramid: the same compute->fragment edge as the RT
            // mask below, and even more load-bearing — the PCSS early-out reads
            // the pyramid through a BINDLESS index, so there is no by-name
            // binding here at all and this read is the ONLY thing ordering the
            // reduction dispatches before the draw that samples them. Whole
            // resource (every mip, every cascade layer): the early-out picks its
            // level per pixel. The pyramid is GENERAL-resident, so the barrier
            // is a memory dependency, not a layout change.
            if (wantsShadows && vfr.ShadowPcssPyramid.IsValid())
                p.Read(vfr.ShadowPcssPyramid, RenderGraph::RGTextureRead::Sampled);
            // Glass transmittance cascade: declare the sampled read so the RG inserts
            // the RenderTarget->ShaderRead transition + orders the tint cascade writes
            // before this world sample (the binding alone forms no producer->consumer edge).
            if (vfr.TransmittanceShadowArray.IsValid())
                p.Read(vfr.TransmittanceShadowArray, RenderGraph::RGTextureRead::Sampled);
            if (wantsShadows && vfr.MsmMoments.IsValid())
                p.Read(vfr.MsmMoments, RenderGraph::RGTextureRead::Sampled);
            // RT shadow-mask: the declared read forms the compute->fragment
            // (StorageWrite->Sampled) edge that orders the ray-query mask pass
            // before this draw — the by-name binding alone forms no edge.
            if (vfr.RTShadowMask.IsValid() && HasKeyword(passKeywords, MaterialKeyword::RTShadowMask))
                p.Read(vfr.RTShadowMask, RenderGraph::RGTextureRead::Sampled);
            if (vfr.ScreenSpaceShadowMask.IsValid() &&
                HasKeyword(passKeywords, MaterialKeyword::ScreenSpaceShadows))
                p.Read(vfr.ScreenSpaceShadowMask, RenderGraph::RGTextureRead::Sampled);
            if (vfr.AreaShadowMap.IsValid())
                p.Read(vfr.AreaShadowMap, RenderGraph::RGTextureRead::Sampled);
            if (vfr.SpotShadowMap.IsValid())
                p.Read(vfr.SpotShadowMap, RenderGraph::RGTextureRead::Sampled);
            if (vfr.PointShadowMap.IsValid())
                p.Read(vfr.PointShadowMap, RenderGraph::RGTextureRead::Sampled);
            // IBL bake -> world edge: these Reads land on the same ids the IBLGen
            // bake's StorageWrites produced (dedup-by-handle), inserting the
            // StorageWrite->Sampled barrier and ordering the bake before this draw.
            if (vfr.IblIrradiance.IsValid())
                p.Read(vfr.IblIrradiance, RenderGraph::RGTextureRead::Sampled);
            if (vfr.IblPrefilter.IsValid())
                p.Read(vfr.IblPrefilter, RenderGraph::RGTextureRead::Sampled);
            if (vfr.IblBrdfLut.IsValid())
                p.Read(vfr.IblBrdfLut, RenderGraph::RGTextureRead::Sampled);
            // ge_gtao samples the AO node's storage-written output: this read is
            // the compute->fragment RAW edge AND the General->ShaderReadOnly
            // transition that matches the descriptor's SHADER_READ_ONLY claim
            // (VUID-vkCmdDraw-None-09600 fired every frame without it — the
            // by-name binding alone forms no edge). Gated exactly like the
            // ge_gtao binding in BuildPassResourcesRG.
            if (targets.GTAO.IsValid() && HasKeyword(passKeywords, MaterialKeyword::GTAO))
                p.Read(targets.GTAO, RenderGraph::RGTextureRead::Sampled);
            // ge_skyBackdrop and ge_volumetricFog: the sky-view LUT and the froxel volume are written
            // by compute earlier in the frame; the by-name bindings alone form no edge.
            DeclareForwardFogReads(p, targets, passKeywords);
            // ge_ddgiResolveRough/Glossy/Irradiance sample the DDGI resolve
            // compute outputs: same compute->fragment RAW edge + layout
            // transition the ge_gtao read above provides, gated exactly like
            // their bindings in BuildPassResourcesRG.
            if (targets.HasDDGIResolve() && HasKeyword(passKeywords, MaterialKeyword::DDGI))
            {
                p.Read(targets.DDGIResolveRough, RenderGraph::RGTextureRead::Sampled);
                p.Read(targets.DDGIResolveGlossy, RenderGraph::RGTextureRead::Sampled);
                p.Read(targets.DDGIResolveIrradiance, RenderGraph::RGTextureRead::Sampled);
            }
            DeclareDdgiGatherReads(p, ddgiReads);
            // ge_sceneColor samples the transmission grab: the read is the
            // copy->draw RAW edge the grab's contract requires (SceneColorGrab.h)
            // — without it ordering rides only the scheduler's declaration-order
            // tie-break. Gated exactly like the ge_sceneColor binding.
            if (targets.SceneGrab.IsValid() &&
                HasKeyword(passKeywords, MaterialKeyword::SceneColorGrab))
                p.Read(targets.SceneGrab, RenderGraph::RGTextureRead::Sampled);
            // Producer-emitted forward draws that sample render-graph textures
            // descriptor-direct registered their imports at emit time
            // (EmitForwardSampledRead — ocean cascades in probe-face captures).
            // Declaring them here orders the writing sim before this draw and
            // restores ShaderReadOnly; without it the draw samples the sim's
            // Storage-state output (the export batch only lands at end of
            // frame). SampledVertex: emitted draws can displace vertices. The
            // stamp check matches the emit's import frame (RGTexture ids are
            // frame-local; a foreign frame must not consume them).
            {
                const auto& pvRes = m_ViewRegistry.PerView(viewId);
                if (pvRes.ForwardSampledFor.IsFor(frame))
                {
                    for (const auto& texture : pvRes.ForwardSampledRG)
                    {
                        if (texture.IsValid())
                            p.Read(texture, RenderGraph::RGTextureRead::SampledVertex);
                    }
                }
                // Buffers a GPU-driven node reads as indirect args / index /
                // vertex-stage SSBOs (CBT terrain, terrain grass). Each carries
                // its access so the arg buffer gets an Indirect edge (not
                // Storage), ordering the producing compute pass before the draw,
                // and its own import frame, since nodes emit from the frame they
                // declare in.
                for (const auto& bufferRead : pvRes.ForwardSampledBufferRG)
                {
                    if (bufferRead.For.IsFor(frame) && bufferRead.Buffer.IsValid())
                        p.Read(bufferRead.Buffer, bufferRead.Access);
                }
            }
            // ge_sceneDepth samples the resolved depth when it is a DISTINCT
            // texture — that read needs its own edge (the AttachDepth below
            // covers only targets.Depth).
            if (targets.DepthResolved.IsValid() && targets.DepthResolved.Id != targets.Depth.Id)
                p.Read(targets.DepthResolved, RenderGraph::RGTextureRead::Sampled);
            // ge_prepassDepth samples the depth attachment itself, attached read-only: the sampled read
            // and the read-only attach meet in the DepthReadOnly layout, and the read orders the
            // fragment stage after the prepass's write.
            if (readsReliefDepth)
                p.Read(targets.Depth, RenderGraph::RGTextureRead::Sampled);
            // Precise pipeline-buffer reads (the old arm's blanket
            // ReadBuffer-over-everything): only Graph-valid entries — the
            // device-local pool imports (ClusterBuffer, LightIndexBuffer)
            // whose compute writers must order before this pass. Upload
            // allocs are host-coherent and get no edge.
            if (auto* instance = m_FrameOrchestrator.PipelineInstanceForFrame(frame))
            {
                if (const auto* fr = instance->FrameResourcesFor(&frame))
                {
                    fr->ForEachBufferBinding(
                        viewId,
                        [&p](StringId nameId, const Pipeline::PipelineBufferBindingRG& b)
                        {
                            if (b.Graph.IsValid())
                            {
                                constexpr StringId kHeightFogParams =
                                    HashStringId(Pipeline::Names::Res::HeightFogParams);
                                p.Read(b.Graph, nameId == kHeightFogParams ? RenderGraph::RGBufferRead::Uniform
                                                                           : RenderGraph::RGBufferRead::Storage);
                            }
                        });
                }
            }
            // Local shadow data UBOs are upload-ring allocs (host-coherent): no
            // declaration needed.

            if (targets.Color.IsValid())
            {
                RenderGraph::RGAttachmentOps col{};
                if (view->targets.clearColor && !colorAlreadyInit &&
                    scope != WorldPassDrawScope::TransmissiveOnly)
                {
                    col.Load = RenderGraph::RGLoadOp::Clear;
                    col.Clear.Color = view->targets.clearColorValue;
                }
                else
                {
                    col.Load = RenderGraph::RGLoadOp::Load;
                }
                col.Store = RenderGraph::RGStoreOp::Store;

                // The multisampled color resolves in the next declared pass.
                if (canResolveColor)
                    p.AttachColor(0, targets.Color, col);
                else if (collapseToResolve)
                    p.AttachColor(0, targets.Resolve, col, targets.ColorRange);
                else
                    p.AttachColor(0, targets.Color, col, targets.ColorRange);
            }
            AttachExtraColors(p, targets);
            if (targets.Depth.IsValid())
            {
                RenderGraph::RGAttachmentOps dops{};
                const bool clearDepthNow =
                    needsClear && view->targets.clearDepth && !suppressDepthClear;
                dops.Load = clearDepthNow ? RenderGraph::RGLoadOp::Clear : RenderGraph::RGLoadOp::Load;
                dops.Store = RenderGraph::RGStoreOp::Store;
                if (clearDepthNow)
                    dops.Clear.Depth = view->targets.clearDepthValue;
                // No stencil clear plumbing: D32 depth targets carry no stencil
                // aspect. The recorder derives the stencil ops from the depth
                // attach — load DontCare, store None when read-only else DontCare.
                // dops.Store is likewise advisory: a ReadOnly attach records None.
                p.AttachDepth(targets.Depth, dops,
                              depthReadOnly ? RenderGraph::RGDepthAccess::ReadOnly
                                            : RenderGraph::RGDepthAccess::ReadWrite,
                              targets.DepthRange);
            }
        },
        [this, viewId, passKeywords, reliefDepthSource, scope, viewportW, viewportH, letterbox, flipViewportY,
         sliceCascadeIndex, drawsRecoveredSlice, fwdCommands,
         prepassTestedHeads,
         prepassDepth, prepassDepthSampler, volumetricFog, volumetricFogSampler,
         res = std::move(resources)](RenderGraph::RGContext& ctx) mutable
        {
            auto* cl = ctx.Cmd;
            if (!cl)
                return;

            if (viewportW != 0 && viewportH != 0)
            {
                if (letterbox.active)
                {
                    cl->SetViewport(static_cast<float>(letterbox.x),
                                    static_cast<float>(letterbox.y),
                                    static_cast<float>(letterbox.width),
                                    static_cast<float>(letterbox.height));
                    cl->SetScissor(letterbox.x, letterbox.y, letterbox.width, letterbox.height);
                }
                else if (flipViewportY)
                {
                    // Flipped-height viewport (origin at the bottom): inverts the
                    // rasterized winding on both backends so the mirror view's
                    // geometry isn't back-face culled. Matches the shadow-debug
                    // overlay's y-flip form.
                    cl->SetViewport(0.0f, static_cast<float>(viewportH),
                                    static_cast<float>(viewportW), -static_cast<float>(viewportH));
                    cl->SetScissor(0, 0, viewportW, viewportH);
                }
                else
                {
                    cl->SetViewport(0.0f, 0.0f, static_cast<float>(viewportW),
                                    static_cast<float>(viewportH));
                    cl->SetScissor(0, 0, viewportW, viewportH);
                }
            }

            const std::span<const WorldDrawBuilder::BatchKey> entityKeys = WorldForwardPassKeys(
                m_WorldDrawBuilder, viewId, scope != WorldPassDrawScope::TransmissiveOnly,
                scope != WorldPassDrawScope::OpaqueOnly, IsSortedTransparentActive(viewId));
            LogMeshPassDiagnostic(
                "color", "pass-enter", viewId,
                entityKeys.size(), fwdCommands.size(),
                m_DrawStreamBuilder ? m_DrawStreamBuilder->GetRangeCount() : 0u);
            // Entity-draw guard: contributors always dispatch when present
            // (they share targets/viewport but record their own pipelines) —
            // the regression the contributor-dispatch test pins.
            const bool runEntityDraws = !entityKeys.empty();
            const bool hasAnyDraws = runEntityDraws || !fwdCommands.empty();
            if (!hasAnyDraws)
            {
                LogMeshPassDiagnostic(
                    "color", "pass-no-draws", viewId,
                    entityKeys.size(), fwdCommands.size(),
                    m_DrawStreamBuilder ? m_DrawStreamBuilder->GetRangeCount() : 0u);
                return;
            }

            GPUScene* gpuScene = GetGPUScene();
            const auto& meshRegistry = GetMeshGPURegistry();

            uint64_t instGpuInstancesAddr = 0;
            if (m_Device && gpuScene && gpuScene->GetInstanceBuffer().IsValid())
                instGpuInstancesAddr =
                    m_Device->GetBufferDeviceAddress(gpuScene->GetInstanceBuffer());

            auto& binder = Materials().Binder();
            // The camera UBO rides a per-pass descriptor set the binder caches
            // per (view, keywords, layout, passInstanceIndex) for a whole
            // frame. A reflection probe bakes six cube faces as six passes of
            // ONE view, each uploading its own face camera, so the slice must
            // discriminate the key — otherwise every face binds the first
            // face's camera.
            if (prepassDepth.IsValid())
            {
                if (const TextureHandle depth = ctx.GetTexture(prepassDepth); depth.IsValid())
                    res.Textures.PushBack({HashStringId("ge_prepassDepth"), depth, prepassDepthSampler});
            }
            BindVolumetricFogVolume(ctx, volumetricFog, volumetricFogSampler, res);
            [[maybe_unused]] const uint64_t uploadedCompatListBytes = UploadedCompatInstanceListBytes(res);
            auto pass = binder.BeginPass(*cl, viewId, ctx, passKeywords, std::move(res),
                                         WorldPassInstanceIndex(sliceCascadeIndex));

            // Scratch push-constant storage referenced by each iteration's
            // DrawBindings.PushConstants span — stable for the whole bind call.
            ComposedPCInstanced pcInst{};

            // GE_DRAW_ATTRIBUTION: indirect-count draws this pass issued
            // (the headline consolidation number; per-group when active).
            uint32_t attribDrawsIssued = 0;
            // The entity draws this pass issued, added to the recent mesh-draw diagnostics at scope exit.
            MeshDrawIssuedTally issuedDraws("color", viewId);
            // The command slots this pass's indirect-count draws reserve in each slice, added to the app frame at
            // scope exit.
            Rendering::IndirectSlotStats* const slotStats =
                m_DrawStreamBuilder ? &m_DrawStreamBuilder->IndirectSlots() : nullptr;
            const char* const slotPassName =
                scope == WorldPassDrawScope::TransmissiveOnly ? "color-transmissive" : "color";
            Rendering::IndirectSlotStats::Tally slotTally(slotStats, slotPassName, static_cast<uint32_t>(viewId),
                                                          sliceCascadeIndex, static_cast<uint8_t>(SlicePhase::A));
            Rendering::IndirectSlotStats::Tally recoveredSlotTally(slotStats, slotPassName,
                                                                   static_cast<uint32_t>(viewId), sliceCascadeIndex,
                                                                   static_cast<uint8_t>(SlicePhase::B));

            StickyGeometryBinder geometryBinder(*cl);

            // One indirect draw per (Material, mesh) batch via the bucketer-
            // written slot — or per (class, pool group) under draw
            // consolidation. `lookup` is the resolved axis pair the scatter
            // published this batch's range under (ResolveDrawStreamLookupKey).
            // FindBatchDrawRange at exec; an unpopulated range (first frame
            // for a newly-spawned batch) is skipped this frame.
            auto recordEntityBatch = [&](const WorldDrawBuilder::BatchKey& key,
                                         const DrawStreamLookupKey& lookup, SlicePhase slice,
                                         Rendering::IndirectSlotStats::Tally& sliceTally)
            {
                const Material* material = key.material;
                if (!material)
                {
                    LogMeshDrawSkipDiagnostic(
                        "color", "material-null", viewId,
                        key.materialIndex, key.meshIndex,
                        m_DrawStreamBuilder && m_DrawStreamBuilder->IntrospectScatter().PipelineReady,
                        false, 0ull, instGpuInstancesAddr,
                        m_Device ? m_Device->GetCapabilities().supportsBufferDeviceAddress : false,
                        m_DrawStreamBuilder ? m_DrawStreamBuilder->GetRangeCount() : 0u);
                    return;
                }
                // Sorted transparent peel (T2/S2): when the sorted transparent pass owns this
                // view's ORDER-DEPENDENT Blend draws this frame, drop them here so they are
                // not also drawn unsorted in the opaque batch order. Order-independent blends
                // (additive/multiply — IsOrderDependentBlendState) stay batched: sorting them
                // gains nothing. When the sorted path is inactive (no order-dependent Blend
                // in the view, or a pipeline without the drain node), Blend rides the batched
                // path as before. Independent of the transmissive scope (peeled in both All
                // and OpaqueOnly opaque passes). MUST match the collection filter in
                // BuildSortedTransparentForView and the extraction class bit exactly
                // (Risk 3) — all three use IsOrderDependentBlendMaterial.
                if (IsOrderDependentBlendMaterial(*material) && IsSortedTransparentActive(viewId))
                {
                    return;
                }
                // The transmissive pass draws the glass after the grab. The opaque pass walks every key while it
                // draws the unsorted blends, so it skips the glass here. The bucketer slot exists either way, so
                // FindSlot is unaffected.
                if (scope == WorldPassDrawScope::OpaqueOnly &&
                    Rendering::HasKeyword(material->GetVariantKey().materialKeywords,
                                          Rendering::MaterialKeyword::Transmission))
                {
                    LogMeshDrawSkipDiagnostic(
                        "color", "scope-opaque-filter", viewId,
                        key.materialIndex, key.meshIndex,
                        m_DrawStreamBuilder && m_DrawStreamBuilder->IntrospectScatter().PipelineReady,
                        false, 0ull, instGpuInstancesAddr,
                        m_Device ? m_Device->GetCapabilities().supportsBufferDeviceAddress : false,
                        m_DrawStreamBuilder ? m_DrawStreamBuilder->GetRangeCount() : 0u);
                    return;
                }
                const auto* entry = meshRegistry.Find(key.mesh);
                if (!entry)
                {
                    LogMeshDrawSkipDiagnostic(
                        "color", "mesh-entry-missing", viewId,
                        key.materialIndex, key.meshIndex,
                        m_DrawStreamBuilder && m_DrawStreamBuilder->IntrospectScatter().PipelineReady,
                        false, 0ull, instGpuInstancesAddr,
                        m_Device ? m_Device->GetCapabilities().supportsBufferDeviceAddress : false,
                        m_DrawStreamBuilder ? m_DrawStreamBuilder->GetRangeCount() : 0u);
                    return;
                }
                Rendering::MeshGPUEntryBindings entryBindings{};
                const bool drawable = meshRegistry.TryGetDrawableBindings(*entry, entryBindings);
                if (!drawable || entry->indexCount == 0)
                {
                    LogMeshDrawSkipDiagnostic(
                        "color", !drawable ? kMeshNotDrawableReason : "index-count-zero",
                        viewId, key.materialIndex, key.meshIndex,
                        m_DrawStreamBuilder && m_DrawStreamBuilder->IntrospectScatter().PipelineReady,
                        false, 0ull, instGpuInstancesAddr,
                        m_Device ? m_Device->GetCapabilities().supportsBufferDeviceAddress : false,
                        m_DrawStreamBuilder ? m_DrawStreamBuilder->GetRangeCount() : 0u);
                    return;
                }

                const Rendering::VertexAttributeFlags effectiveFlags =
                    BoundStreamVertexFlags(*entry, entryBindings, material->IgnoresVertexColor());

                const Rendering::MaterialKeyword entityKeywords =
                    WorldEntityColorKeywords(passKeywords, material->GetVariantKey().materialKeywords,
                                             material->GetAlphaMode(), reliefDepthSource);
                // A head the prepass draws this frame tests Equal against its depth (MaskHeadsTestingPrepassCoverage).
                const bool headTestsPrepassCoverage = std::binary_search(
                    prepassTestedHeads.begin(), prepassTestedHeads.end(), MaskHeadId(key.materialIndex, key.meshIndex));

                // Compatibility profile: no GPU scatter and no device addresses.
                // The CPU draw stream's frustum-culled instance list replaces
                // the indirection buffer — ONE instanced DrawIndexed per batch,
                // the batch's offset into the view's CompatInstanceList riding
                // a push constant the vertex stage adds gl_InstanceIndex to
                // (instance_io.glsl's compat branch).
                if (m_Profile.IsCompat())
                {
                    const CpuDrawStreamBuilder::InstanceList instances =
                        m_CpuDrawStream.GetInstances(viewId, key.materialIndex, key.meshIndex,
                                                     CpuDrawStreamBuilder::InstanceSet::Camera);
                    if (instances.Count == 0u)
                        return;
                    assert(uploadedCompatListBytes == m_CpuDrawStream.GetIndexList(viewId).size_bytes() &&
                           "the view's instance list was rebuilt after its first pass declared");

                    auto [p, ve] = m_MaterialSystem.Variants().GetOrCompileColorVariant(
                        *material, effectiveFlags, entry->topology, entityKeywords, m_FrontFace,
                        ColorDepthTest::Material, ctx);
                    if (!p.IsValid())
                    {
                        LogMeshDrawSkipDiagnostic(
                            "color", "color-pipeline-invalid", viewId,
                            key.materialIndex, key.meshIndex, false, false, 0ull,
                            instGpuInstancesAddr, false, 0u);
                        return;
                    }

                    geometryBinder.BindMesh(effectiveFlags, entryBindings);

                    // firstInstance stays 0: it does not reach gl_InstanceIndex
                    // through SPIRV-Cross/Metal, so the list offset is the push
                    // constant on every compat backend.
                    const uint32_t compatListFirst = instances.First;
                    Engine::Renderer::DrawBindings compatBindings{};
                    compatBindings.PushConstants = std::span<const std::byte>(
                        reinterpret_cast<const std::byte*>(&compatListFirst),
                        sizeof(compatListFirst));

                    const auto resolvedPipe = binder.BindMaterialForDraw(
                        pass, *material, effectiveFlags, compatBindings, p,
                        ve ? ve->VariantMeta.get() : nullptr, /*pipelineSetCount=*/0,
                        ve ? std::span<const Rendering::DescriptorSetLayoutId>(ve->SetLayouts)
                           : std::span<const Rendering::DescriptorSetLayoutId>{});
                    if (!resolvedPipe.IsValid())
                    {
                        LogMeshDrawSkipDiagnostic(
                            "color", "material-bind-invalid", viewId,
                            key.materialIndex, key.meshIndex, false, false, 0ull,
                            instGpuInstancesAddr, false, 0u);
                        return;
                    }

                    cl->DrawIndexed(entry->indexCount, instances.Count, entry->firstIndex,
                                    static_cast<int32_t>(entry->vertexOffset),
                                    /*firstInstance=*/0u);
                    attribDrawsIssued += 1u;
                    issuedDraws.Add(key.materialIndex, key.meshIndex, 1u, 0u);
                    return;
                }

                if (!m_DrawStreamBuilder || !m_DrawStreamBuilder->GetOrCreateScatterPipeline().IsValid())
                {
                    LogMeshDrawSkipDiagnostic(
                        "color", "drawstream-pipeline-invalid", viewId,
                        key.materialIndex, key.meshIndex,
                        false, false, 0ull, instGpuInstancesAddr,
                        m_Device ? m_Device->GetCapabilities().supportsBufferDeviceAddress : false,
                        m_DrawStreamBuilder ? m_DrawStreamBuilder->GetRangeCount() : 0u);
                    return;
                }
                // The pass's own Color-table slice; the caller resolved both axes.
                // The representative material (key.material) binds the PSO.
                const Rendering::GPUDrawStreamBuilder::BatchDrawRange drawRange =
                    m_DrawStreamBuilder->FindBatchDrawRange(
                        static_cast<uint32_t>(viewId), sliceCascadeIndex,
                        lookup.classKey, lookup.meshKey, slice);
                if (!drawRange.IsValid() || !m_Device)
                {
                    LogMeshDrawSkipDiagnostic(
                        "color", !m_Device ? "device-null" : "draw-range-invalid", viewId,
                        key.materialIndex, key.meshIndex,
                        true, drawRange.IsValid(), 0ull, instGpuInstancesAddr,
                        m_Device ? m_Device->GetCapabilities().supportsBufferDeviceAddress : false,
                        m_DrawStreamBuilder->GetRangeCount());
                    return;
                }
                // The indirection that the range's records index: records carry
                // arena-global firstInstance, so one BDA serves every batch and slice of a call.
                const uint64_t slotIndirectionBda = drawRange.indirectionAddress;
                if (slotIndirectionBda == 0 || instGpuInstancesAddr == 0)
                {
                    LogMeshDrawSkipDiagnostic(
                        "color", slotIndirectionBda == 0 ? "indirection-bda-zero" : "instance-bda-zero",
                        viewId, key.materialIndex, key.meshIndex,
                        true, true, slotIndirectionBda, instGpuInstancesAddr,
                        m_Device->GetCapabilities().supportsBufferDeviceAddress,
                        m_DrawStreamBuilder->GetRangeCount());
                    return;
                }

                pcInst.indirectionAddr  = slotIndirectionBda;
                pcInst.gpuInstancesAddr = instGpuInstancesAddr;
                std::span<const std::byte> pcBytes(
                    reinterpret_cast<const std::byte*>(&pcInst), sizeof(pcInst));

                Engine::Renderer::DrawBindings drawBindings{};
                drawBindings.PushConstants = pcBytes;

                geometryBinder.BindMesh(effectiveFlags, entryBindings);

                // Draw one segment: compile the color variant for its winding
                // (mirrored instances flip relative to the view base) and its
                // fade state, bind, and issue the indirect draw. Only segments
                // present in the range compile a variant, so mirror-free scenes
                // never compile the flipped winding.
                auto issueSegment =
                    [&](Rendering::FrontFace winding, bool crossfading,
                        const Rendering::GPUDrawStreamBuilder::BatchDrawSegment& seg)
                {
                    const size_t   cmdOffset    = seg.cmdByteOffset;
                    const size_t   countOffset  = seg.countByteOffset;
                    const uint32_t maxDrawCount = seg.maxDrawCount;
                    // Per-SEGMENT, never per-view: the dither's `discard` costs
                    // early-Z on every fragment of every draw it is compiled
                    // into, and only a tail segment's records can carry a
                    // non-zero fade code.
                    const Rendering::MaterialKeyword segmentKeywords =
                        crossfading ? (entityKeywords | Rendering::MaterialKeyword::LodCrossfade)
                                    : entityKeywords;
                    // Equal only on a head segment of the base winding, the one the prepass head was asked for.
                    // A tail keeps nearer-or-equal: the prepass skips a tail while its dither variant compiles.
                    const ColorDepthTest headDepthTest =
                        headTestsPrepassCoverage && winding == m_FrontFace ? ColorDepthTest::EqualToPrepass
                                                                           : ColorDepthTest::Material;
                    const ColorDepthTest segmentDepthTest = crossfading ? ColorDepthTest::Material : headDepthTest;
                    auto variant = m_MaterialSystem.Variants().GetOrCompileColorVariant(
                        *material, effectiveFlags, entry->topology, segmentKeywords, winding, segmentDepthTest, ctx);
                    if (!variant.first.IsValid() && segmentDepthTest == ColorDepthTest::EqualToPrepass)
                    {
                        // The Equal pipeline is still building: the nearer-or-equal one gives the same pixels.
                        variant = m_MaterialSystem.Variants().GetOrCompileColorVariant(
                            *material, effectiveFlags, entry->topology, segmentKeywords, winding,
                            ColorDepthTest::Material, ctx);
                    }
                    if (!variant.first.IsValid() && crossfading)
                    {
                        // A fading instance has no head record, so a skipped cold tail vanishes. It takes the
                        // nearer-or-equal head, which this pass draws, or for an Equal head, which the scene warm and
                        // the first Equal miss request. Both levels then draw solid: overdraw and a pop, no hole.
                        variant = m_MaterialSystem.Variants().GetOrCompileColorVariant(
                            *material, effectiveFlags, entry->topology, entityKeywords, winding,
                            ColorDepthTest::Material, ctx);
                    }
                    auto [p, ve] = variant;
                    if (!p.IsValid())
                    {
                        LogMeshDrawSkipDiagnostic(
                            "color", "color-pipeline-invalid", viewId,
                            key.materialIndex, key.meshIndex, true,
                            false, slotIndirectionBda, instGpuInstancesAddr,
                            m_Device->GetCapabilities().supportsBufferDeviceAddress,
                            m_DrawStreamBuilder->GetRangeCount());
                        return;
                    }
                    const auto resolvedPipe = binder.BindMaterialForDraw(
                        pass, *material, effectiveFlags, drawBindings, p,
                        ve ? ve->VariantMeta.get() : nullptr, /*pipelineSetCount=*/0,
                        ve ? std::span<const Rendering::DescriptorSetLayoutId>(ve->SetLayouts)
                           : std::span<const Rendering::DescriptorSetLayoutId>{});
                    if (!resolvedPipe.IsValid())
                    {
                        LogMeshDrawSkipDiagnostic(
                            "color", "material-bind-invalid", viewId,
                            key.materialIndex, key.meshIndex,
                            true, true, slotIndirectionBda, instGpuInstancesAddr,
                            m_Device->GetCapabilities().supportsBufferDeviceAddress,
                            m_DrawStreamBuilder->GetRangeCount());
                        return;
                    }
                    issuedDraws.Add(key.materialIndex, key.meshIndex, maxDrawCount,
                                    m_DrawStreamBuilder ? m_DrawStreamBuilder->GetRangeCount() : 0u);
                    cl->DrawIndexedIndirectCount(
                        drawRange.recordBuffer,
                        drawRange.countBuffer,
                        maxDrawCount, // exact per-batch bound (snapshot capacity)
                        /*stride=*/5u * sizeof(uint32_t),
                        cmdOffset,
                        countOffset);
                    ++attribDrawsIssued;
                    sliceTally.Add(maxDrawCount);
                };

                // Segments() yields the same heads and crossfade tails per winding
                // as the depth prepass. Tails are absent when crossfades are off
                // or no row in the run can hold a pair.
                const Rendering::FrontFace baseWinding = m_FrontFace;
                for (const auto& sd : drawRange.Segments())
                    issueSegment(sd.mirrored ? Rendering::FlipWinding(baseWinding) : baseWinding,
                                 sd.crossfading, sd.segment);
            };

            auto recordContributor = [&](const DrawCommand& cmd)
            {
                const auto* material = cmd.Material;
                if (!material)
                    return;

                const Rendering::MeshGPUEntry* meshEntry = nullptr;
                Rendering::MeshGPUEntryBindings meshBindings{};
                Rendering::VertexAttributeFlags effectiveFlags = cmd.VertexFlags;
                if (cmd.Geometry.Mesh.IsValid())
                {
                    meshEntry = meshRegistry.Find(cmd.Geometry.Mesh);
                    if (!meshEntry || meshEntry->indexCount == 0)
                        return;
                    if (!meshRegistry.TryGetDrawableBindings(*meshEntry, meshBindings))
                        return;
                    effectiveFlags = BoundStreamVertexFlags(
                        *meshEntry, meshBindings, material->IgnoresVertexColor());
                }

                Rendering::PipelineHandle resolvedPipe{};
                if (cmd.InternedPipeline.IsValid())
                    resolvedPipe = ctx.GetOrCreatePipelineVariant(cmd.InternedPipeline);
                const bool usedInternedPipeline = resolvedPipe.IsValid();
                const Rendering::ShaderMeta* variantMeta = cmd.PipelineMeta;
                std::span<const Rendering::DescriptorSetLayoutId> pipelineSetLayouts;
                if (!usedInternedPipeline)
                {
                    const Rendering::MaterialKeyword contributorKeywords =
                        Rendering::ContributorColorKeywords(passKeywords, cmd.PassKeywords,
                                                            meshEntry != nullptr);
                    // Contributor draws are explicit DrawCommands, not the
                    // GPU-driven parity-split batches, so they always use the
                    // view's base winding.
                    auto [p, ve] = m_MaterialSystem.Variants().GetOrCompileColorVariant(
                        *material, effectiveFlags, ContributorTopology(meshEntry),
                        contributorKeywords, m_FrontFace, ColorDepthTest::Material, ctx);
                    resolvedPipe = p;
                    if (ve)
                    {
                        variantMeta = ve->VariantMeta.get();
                        pipelineSetLayouts = ve->SetLayouts;
                    }
                }
                if (!resolvedPipe.IsValid())
                    return;

                const Rendering::VertexAttributeFlags bindFlags =
                    usedInternedPipeline ? cmd.VertexFlags : effectiveFlags;
                if (meshEntry)
                {
                    geometryBinder.BindMesh(bindFlags, meshBindings);
                }
                else
                {
                    geometryBinder.BindVertexBuffer(cmd.Geometry.AltGeom.VB, Rendering::VertexBinding::Core);
                    geometryBinder.BindIndexBuffer(cmd.Geometry.AltGeom.IB, cmd.Geometry.AltGeom.IndexType);
                }

                // Empty SetLayouts span: the binder's conservative clear fires
                // once per contributor pipeline change (at most once per frame
                // for pinned-pipeline contributors).
                const auto bound = binder.BindMaterialForDraw(
                    pass, *material, bindFlags, cmd.Bindings, resolvedPipe,
                    variantMeta, /*pipelineSetCount=*/0, pipelineSetLayouts);
                if (!bound.IsValid())
                    return;

                if (cmd.UseIndirect && cmd.IndirectCommandBuffer.IsValid())
                {
                    cl->DrawIndexedIndirectCount(
                        cmd.IndirectCommandBuffer,
                        cmd.IndirectCountBuffer,
                        cmd.IndirectMaxDrawCount,
                        cmd.IndirectStride,
                        cmd.IndirectCommandOffset,
                        cmd.IndirectCountOffset);
                    slotTally.Add(cmd.IndirectMaxDrawCount);
                }
                else if (cmd.SubDraws.empty())
                {
                    const uint32_t indexCount = (cmd.IndexCount != 0 || !meshEntry)
                        ? cmd.IndexCount
                        : meshEntry->indexCount;
                    const uint32_t firstIndex = (cmd.IndexCount != 0 || !meshEntry)
                        ? cmd.FirstIndex
                        : meshEntry->firstIndex;
                    const int32_t vertexOffset = (cmd.IndexCount != 0 || !meshEntry)
                        ? cmd.VertexOffset
                        : static_cast<int32_t>(meshEntry->vertexOffset);
                    cl->DrawIndexed(indexCount, cmd.InstanceCount,
                                    firstIndex, vertexOffset, cmd.FirstInstance);
                }
                else
                {
                    for (const auto& sub : cmd.SubDraws)
                    {
                        cl->DrawIndexed(sub.IndexCount, sub.InstanceCount,
                                        sub.FirstIndex, sub.VertexOffset, sub.FirstInstance);
                    }
                }
            };

            // The recorders do the lookup, the consolidation and the draw guards.
            const std::span<const uint32_t> meshGroups = runEntityDraws
                ? MeshPoolGroupSpanForDraws() : std::span<const uint32_t>{};
            // A later scatter or thumbnail can refresh the group map after this pass was declared.
            // Fall back to claiming from the live keys if any input changed or this is a mixed list.
            const auto prepared = meshGroups.empty() ? std::nullopt
                : ForwardDrawGroups::Find(m_WorldDrawBuilder, viewId, m_MeshPoolGroups, entityKeys);
            auto* claimed = meshGroups.empty() || prepared ? nullptr : &BeginColorDrawClaims(entityKeys.size());
            const DrawProducerRegistry::ScopeNameTable& producerNames = DrawProducerRegistry::ScopeNames();
            const auto recordEntity = [&](const WorldDrawBuilder::BatchKey& key)
            {
                ctx.SetProfilerScope(producerNames[DrawProducerRegistry::kInstances].data());
                // Color-table slices key on the color class whatever their cascade index.
                const DrawStreamLookupKey lookup = ResolveDrawStreamLookupKey(
                    key, sliceCascadeIndex,
                    Rendering::MaterialDepthClass::MaterialDependent, meshGroups);
                if (claimed && !ClaimConsolidatedDraw(*claimed, lookup))
                    return;
                recordEntityBatch(key, lookup, SlicePhase::A, slotTally);
                if (drawsRecoveredSlice)
                    recordEntityBatch(key, lookup, SlicePhase::B, recoveredSlotTally);
            };
            const auto recordScopedContributor = [&](const DrawCommand& cmd)
            {
                ctx.SetProfilerScope(producerNames[cmd.Producer].data());
                recordContributor(cmd);
            };
            DrainWorldForwardOpaqueFirst(
                prepared.value_or(entityKeys),
                scope != WorldPassDrawScope::TransmissiveOnly
                    ? fwdCommands : std::span<const DrawCommand>{},
                recordEntity, recordScopedContributor);
            ctx.SetProfilerScope(nullptr);

            if (DrawAttributionEnabled())
                LogDrawAttribution("color", viewId, entityKeys.size(), attribDrawsIssued,
                                   pass.PipelineBinds, pass.DescriptorBinds,
                                   m_MeshPoolGroups.LiveGroupCount());

            binder.EndPass(pass);
        });

    if (canResolveColor && result.Pass.IsValid())
    {
        const Rendering::Passes::MsaaResolveViewBuffers resolveView = PipelineMsaaResolveViewBuffers(
            m_FrameOrchestrator.PipelineInstanceForFrame(frame), frame, viewId, m_DefaultPlaceholderBuffer);
        nameVariant.Kind = WorldPassNameKind::ColorResolve;
        Rendering::Passes::AddMsaaColorResolvePassRG(frame, targets.Color, targets.Resolve, targets.BloomSampleDelta,
                                                     resolveView, WorldPassName(*view, nameVariant).c_str());
    }
    return result;
}

std::optional<Rendering::PipelineFormatKey> RenderServices::ForwardCommandPassFormatKey(
    const Rendering::RenderGraph::RGFrame& frame, const WorldPassTargetsRG& targets)
{
    return WorldColorFormatKey(frame, targets, ForwardPassRendersIntoResolve(frame, targets));
}

Rendering::RenderGraph::RGPass RenderServices::AddForwardCommandPassForView(
    Rendering::RenderGraph::RGFrame& frame, ViewId viewId,
    const WorldPassTargetsRG& targets, MaterialKeyword passKeywords,
    std::span<const DrawCommand> commands,
    std::span<const Rendering::RenderGraph::RGTexture> sampledTextures,
    const char* passName,
    std::span<const ForwardBufferReadRG> sampledBuffers,
    Rendering::RenderGraph::RGDepthAccess depthAccess)
{
    namespace RenderGraph = Rendering::RenderGraph;

    if (commands.empty())
        return {};

    const ViewDesc* view = nullptr;
    for (const auto& v : m_ViewRegistry.GetViews())
    {
        if (v.id == viewId)
        {
            view = &v;
            break;
        }
    }
    if (!view || (!targets.Color.IsValid() && !targets.Depth.IsValid()))
        return {};

    auto& vfr = ViewFrameRGFor(frame, viewId);
    const bool wantsShadows =
        Rendering::HasKeyword(passKeywords, Rendering::MaterialKeyword::Shadows);
    const RenderGraph::RGTexture shadowArr =
        (wantsShadows && vfr.ShadowMapArray.IsValid()) ? vfr.ShadowMapArray : RenderGraph::RGTexture{};

    const bool collapseToResolve = ForwardPassRendersIntoResolve(frame, targets);
    bool canResolveColor = false;
    if (targets.Color.IsValid() && targets.Resolve.IsValid() &&
        targets.Resolve.Id != targets.Color.Id)
    {
        const auto& colorDesc = frame.Graph().ResourceDesc(targets.Color.Id);
        const auto& resolveDesc = frame.Graph().ResourceDesc(targets.Resolve.Id);
        if (resolveDesc.SampleCount == 1u && colorDesc.SampleCount > 1u)
            canResolveColor = Rendering::Passes::CanResolveMsaaColor(
                static_cast<Rendering::TextureFormat>(colorDesc.Format), colorDesc.SampleCount,
                static_cast<Rendering::TextureFormat>(resolveDesc.Format), resolveDesc.SampleCount);
    }

    uint32_t viewportW = 0;
    uint32_t viewportH = 0;
    {
        const RenderGraph::RGTexture vpTex =
            targets.Resolve.IsValid() ? targets.Resolve : targets.Color;
        if (vpTex.IsValid())
        {
            const auto& d = frame.Graph().ResourceDesc(vpTex.Id);
            viewportW = d.Width;
            viewportH = d.Height;
        }
    }
    const ViewLetterbox letterbox = m_ViewRegistry.GetViewLetterbox(viewId);
    const bool flipViewportY = m_ViewRegistry.GetViewWorldPassFlipY(viewId);

    // Raster domain: contributor draws land in the same jittered raster as the
    // world pass (no-op when TAA is off).
    auto cam = frame.AllocUpload<CameraData>();
    if (cam.Valid())
        *cam.Ptr = m_ViewRegistry.ResolveJitteredCameraData(viewId, frame.FrameIndex(),
                                                            viewportW, viewportH);

    ResolvedPassResources resources =
        BuildPassResourcesRG(frame, viewId, passKeywords, &targets, cam.Buffer, cam.Offset);
    const DDGIProbeFeature::GatherReadsRG ddgiReads =
        ImportDdgiGatherReads(frame, GetFeature<DDGIProbeFeature>(), passKeywords);

    const RenderGraph::RGTexture volumetricFog =
        HasKeyword(passKeywords, MaterialKeyword::VolumetricFog) ? targets.VolumetricFog : RenderGraph::RGTexture{};
    const SamplerHandle volumetricFogSampler = m_Textures->GetSampler(Rendering::SamplerPreset::LinearClamp);

    const auto passCommands = CopyCommandsForPass(frame, commands);
    const ForwardPassNames names =
        KeptForwardPassNames(*view, passName && passName[0] != '\0' ? passName : "ForwardCommands");

    const RenderGraph::RGPass drawPass = frame.AddPass(
        names.Pass.c_str(), Rendering::PassPhase::kWorldRender,
        [&](RenderGraph::RGPassBuilder& p)
        {
            if (shadowArr.IsValid())
                p.Read(shadowArr, RenderGraph::RGTextureRead::Sampled);
            // PCSS min/max pyramid: same bindless-consumer edge as the entity
            // world pass — forward contributors run the same PCSS early-out, and
            // the bindless fetch forms no edge of its own.
            if (wantsShadows && vfr.ShadowPcssPyramid.IsValid())
                p.Read(vfr.ShadowPcssPyramid, RenderGraph::RGTextureRead::Sampled);
            // Glass transmittance cascade: declare the sampled read so the RG inserts
            // the RenderTarget->ShaderRead transition + orders the tint cascade writes
            // before this world sample (the binding alone forms no producer->consumer edge).
            if (vfr.TransmittanceShadowArray.IsValid())
                p.Read(vfr.TransmittanceShadowArray, RenderGraph::RGTextureRead::Sampled);
            if (wantsShadows && vfr.MsmMoments.IsValid())
                p.Read(vfr.MsmMoments, RenderGraph::RGTextureRead::Sampled);
            // RT shadow-mask: same compute->fragment ordering edge as the
            // entity world pass — forward contributors sample the same mask.
            if (vfr.RTShadowMask.IsValid())
                p.Read(vfr.RTShadowMask, RenderGraph::RGTextureRead::Sampled);
            if (vfr.ScreenSpaceShadowMask.IsValid())
                p.Read(vfr.ScreenSpaceShadowMask, RenderGraph::RGTextureRead::Sampled);
            if (vfr.AreaShadowMap.IsValid())
                p.Read(vfr.AreaShadowMap, RenderGraph::RGTextureRead::Sampled);
            if (vfr.SpotShadowMap.IsValid())
                p.Read(vfr.SpotShadowMap, RenderGraph::RGTextureRead::Sampled);
            if (vfr.PointShadowMap.IsValid())
                p.Read(vfr.PointShadowMap, RenderGraph::RGTextureRead::Sampled);
            if (vfr.IblIrradiance.IsValid())
                p.Read(vfr.IblIrradiance, RenderGraph::RGTextureRead::Sampled);
            if (vfr.IblPrefilter.IsValid())
                p.Read(vfr.IblPrefilter, RenderGraph::RGTextureRead::Sampled);
            if (vfr.IblBrdfLut.IsValid())
                p.Read(vfr.IblBrdfLut, RenderGraph::RGTextureRead::Sampled);
            // ge_gtao: same compute->fragment edge + General->ShaderReadOnly
            // transition as the entity world pass (the by-name binding alone
            // forms no edge; VUID-vkCmdDraw-None-09600 otherwise). Gated
            // exactly like the ge_gtao binding in BuildPassResourcesRG.
            if (targets.GTAO.IsValid() && HasKeyword(passKeywords, MaterialKeyword::GTAO))
                p.Read(targets.GTAO, RenderGraph::RGTextureRead::Sampled);
            // ge_skyBackdrop and ge_volumetricFog: the sky-view LUT and the froxel volume are written
            // by compute earlier in the frame; the by-name bindings alone form no edge.
            DeclareForwardFogReads(p, targets, passKeywords);
            // ge_ddgiResolveRough/Glossy/Irradiance sample the DDGI resolve
            // compute outputs: same compute->fragment RAW edge + layout
            // transition the ge_gtao read above provides, gated exactly like
            // their bindings in BuildPassResourcesRG.
            if (targets.HasDDGIResolve() && HasKeyword(passKeywords, MaterialKeyword::DDGI))
            {
                p.Read(targets.DDGIResolveRough, RenderGraph::RGTextureRead::Sampled);
                p.Read(targets.DDGIResolveGlossy, RenderGraph::RGTextureRead::Sampled);
                p.Read(targets.DDGIResolveIrradiance, RenderGraph::RGTextureRead::Sampled);
            }
            DeclareDdgiGatherReads(p, ddgiReads);
            // ge_sceneColor: same copy->draw RAW edge as the entity world pass
            // (see the SceneColorGrab.h contract). Gated like the binding.
            if (targets.SceneGrab.IsValid() &&
                HasKeyword(passKeywords, MaterialKeyword::SceneColorGrab))
                p.Read(targets.SceneGrab, RenderGraph::RGTextureRead::Sampled);
            // ge_sceneDepth samples the resolved depth. The id-match arm skips the declaration
            // when it aliases the depth ATTACHMENT — but the attach contributes only its own
            // scope, and a read-only one is DepthRead alone (EARLY/LATE_FRAGMENT_TESTS +
            // DEPTH_STENCIL_ATTACHMENT_READ). A contributor that texelFetches ge_sceneDepth
            // (gpu_fog_particles.glsl) needs FRAGMENT_SHADER + SHADER_READ in the same consumer
            // scope, or the prior depth write is available to it but not VISIBLE. Declaring both
            // unions the stages and access masks; the layout meet resolves to DepthReadOnly,
            // legal for sampling and for the read-only attach alike. Gated on ReadOnly on
            // purpose: a sampled read beside a ReadWrite attach is the same-pass
            // sample-what-you-write feedback loop the barrier builder asserts on.
            if (targets.DepthResolved.IsValid() &&
                (targets.DepthResolved.Id != targets.Depth.Id ||
                 depthAccess == RenderGraph::RGDepthAccess::ReadOnly))
                p.Read(targets.DepthResolved, RenderGraph::RGTextureRead::Sampled);
            // SampledVertex: caller-supplied textures can feed vertex modifiers
            // (the ocean cascades displace vertices), so the consumer scope must
            // cover the vertex stage as well as fragment. Fragment-only entries
            // just get a slightly wider dst scope.
            for (const auto& texture : sampledTextures)
            {
                if (texture.IsValid())
                    p.Read(texture, RenderGraph::RGTextureRead::SampledVertex);
            }
            // Compute-written buffers the draw consumes (GPU-driven producers like
            // CBT: indirect args + index + vertex-stage SSBOs). The declared read is
            // what orders this pass after the producing compute pass and lands the
            // buffer barrier — the bind alone forms no edge.
            for (const auto& bufferRead : sampledBuffers)
            {
                if (bufferRead.Buffer.IsValid())
                    p.Read(bufferRead.Buffer, bufferRead.Access);
            }
            if (auto* instance = m_FrameOrchestrator.PipelineInstanceForFrame(frame))
            {
                if (const auto* fr = instance->FrameResourcesFor(&frame))
                {
                    fr->ForEachBufferBinding(
                        viewId,
                        [&p](StringId nameId, const Pipeline::PipelineBufferBindingRG& b)
                        {
                            if (b.Graph.IsValid())
                            {
                                constexpr StringId kHeightFogParams =
                                    HashStringId(Pipeline::Names::Res::HeightFogParams);
                                p.Read(b.Graph, nameId == kHeightFogParams ? RenderGraph::RGBufferRead::Uniform
                                                                           : RenderGraph::RGBufferRead::Storage);
                            }
                        });
                }
            }

            if (targets.Color.IsValid())
            {
                RenderGraph::RGAttachmentOps col{};
                col.Load = RenderGraph::RGLoadOp::Load;
                col.Store = RenderGraph::RGStoreOp::Store;
                // The multisampled color resolves in the next declared pass.
                if (canResolveColor)
                    p.AttachColor(0, targets.Color, col);
                else if (collapseToResolve)
                    p.AttachColor(0, targets.Resolve, col, targets.ColorRange);
                else
                    p.AttachColor(0, targets.Color, col, targets.ColorRange);
            }
            AttachExtraColors(p, targets);
            if (targets.Depth.IsValid())
            {
                RenderGraph::RGAttachmentOps dops{};
                // Contributors always composite over an already-rasterized scene: never a
                // clear, so no view-level clear config reaches this pass. `dops.Store` is
                // advisory — a ReadOnly attach records RGStoreOp::None (preserve, write
                // nothing) whatever it says.
                dops.Load = RenderGraph::RGLoadOp::Load;
                dops.Store = RenderGraph::RGStoreOp::Store;
                p.AttachDepth(targets.Depth, dops, depthAccess, targets.DepthRange);
            }
        },
        [this, viewId, passKeywords, viewportW, viewportH, letterbox, flipViewportY, volumetricFog,
         volumetricFogSampler, passCommands,
         res = std::move(resources)](RenderGraph::RGContext& ctx) mutable
        {
            auto* cl = ctx.Cmd;
            if (!cl)
                return;
            BindVolumetricFogVolume(ctx, volumetricFog, volumetricFogSampler, res);

            if (viewportW != 0 && viewportH != 0)
            {
                if (letterbox.active)
                {
                    cl->SetViewport(static_cast<float>(letterbox.x),
                                    static_cast<float>(letterbox.y),
                                    static_cast<float>(letterbox.width),
                                    static_cast<float>(letterbox.height));
                    cl->SetScissor(letterbox.x, letterbox.y, letterbox.width, letterbox.height);
                }
                else if (flipViewportY)
                {
                    cl->SetViewport(0.0f, static_cast<float>(viewportH),
                                    static_cast<float>(viewportW), -static_cast<float>(viewportH));
                    cl->SetScissor(0, 0, viewportW, viewportH);
                }
                else
                {
                    cl->SetViewport(0.0f, 0.0f, static_cast<float>(viewportW),
                                    static_cast<float>(viewportH));
                    cl->SetScissor(0, 0, viewportW, viewportH);
                }
            }

            const auto& meshRegistry = GetMeshGPURegistry();
            auto& binder = Materials().Binder();
            auto pass = binder.BeginPass(*cl, viewId, ctx, passKeywords, std::move(res), 0);
            // The command slots this pass's indirect-count draws reserve, added to the app frame at scope exit.
            Rendering::IndirectSlotStats::Tally slotTally(
                m_DrawStreamBuilder ? &m_DrawStreamBuilder->IndirectSlots() : nullptr, "forward",
                static_cast<uint32_t>(viewId), Rendering::GPUDrawStreamBuilder::kCascadeIndexNone,
                static_cast<uint8_t>(Rendering::GPUDrawStreamBuilder::SlicePhase::A));

            StickyGeometryBinder geometryBinder(*cl);

            for (const DrawCommand& cmd : passCommands)
            {
                const auto* material = cmd.Material;
                if (!material)
                    continue;

                const Rendering::MeshGPUEntry* meshEntry = nullptr;
                Rendering::MeshGPUEntryBindings meshBindings{};
                Rendering::VertexAttributeFlags effectiveFlags = cmd.VertexFlags;
                if (cmd.Geometry.Mesh.IsValid())
                {
                    meshEntry = meshRegistry.Find(cmd.Geometry.Mesh);
                    if (!meshEntry || meshEntry->indexCount == 0)
                        continue;
                    if (!meshRegistry.TryGetDrawableBindings(*meshEntry, meshBindings))
                        continue;
                    effectiveFlags = BoundStreamVertexFlags(
                        *meshEntry, meshBindings, material->IgnoresVertexColor());
                }

                Rendering::PipelineHandle resolvedPipe{};
                if (cmd.InternedPipeline.IsValid())
                    resolvedPipe = ctx.GetOrCreatePipelineVariant(cmd.InternedPipeline);
                const bool usedInternedPipeline = resolvedPipe.IsValid();
                const Rendering::ShaderMeta* variantMeta = cmd.PipelineMeta;
                std::span<const Rendering::DescriptorSetLayoutId> pipelineSetLayouts;
                if (!usedInternedPipeline)
                {
                    const Rendering::MaterialKeyword contributorKeywords =
                        Rendering::ContributorColorKeywords(passKeywords, cmd.PassKeywords,
                                                            meshEntry != nullptr);
                    // Contributor draws use the view's base winding (not parity-split).
                    auto [p, ve] = m_MaterialSystem.Variants().GetOrCompileColorVariant(
                        *material, effectiveFlags, ContributorTopology(meshEntry),
                        contributorKeywords, m_FrontFace, ColorDepthTest::Material, ctx);
                    resolvedPipe = p;
                    if (ve)
                    {
                        variantMeta = ve->VariantMeta.get();
                        pipelineSetLayouts = ve->SetLayouts;
                    }
                }
                if (!resolvedPipe.IsValid())
                    continue;

                const Rendering::VertexAttributeFlags bindFlags =
                    usedInternedPipeline ? cmd.VertexFlags : effectiveFlags;
                if (meshEntry)
                {
                    geometryBinder.BindMesh(bindFlags, meshBindings);
                }
                else
                {
                    geometryBinder.BindVertexBuffer(cmd.Geometry.AltGeom.VB, Rendering::VertexBinding::Core);
                    geometryBinder.BindIndexBuffer(cmd.Geometry.AltGeom.IB, cmd.Geometry.AltGeom.IndexType);
                }

                const auto bound = binder.BindMaterialForDraw(
                    pass, *material, bindFlags, cmd.Bindings, resolvedPipe,
                    variantMeta, /*pipelineSetCount=*/0, pipelineSetLayouts);
                if (!bound.IsValid())
                    continue;

                if (cmd.UseIndirect && cmd.IndirectCommandBuffer.IsValid())
                {
                    cl->DrawIndexedIndirectCount(
                        cmd.IndirectCommandBuffer,
                        cmd.IndirectCountBuffer,
                        cmd.IndirectMaxDrawCount,
                        cmd.IndirectStride,
                        cmd.IndirectCommandOffset,
                        cmd.IndirectCountOffset);
                    slotTally.Add(cmd.IndirectMaxDrawCount);
                }
                else if (cmd.SubDraws.empty())
                {
                    const uint32_t indexCount = (cmd.IndexCount != 0 || !meshEntry)
                        ? cmd.IndexCount
                        : meshEntry->indexCount;
                    const uint32_t firstIndex = (cmd.IndexCount != 0 || !meshEntry)
                        ? cmd.FirstIndex
                        : meshEntry->firstIndex;
                    const int32_t vertexOffset = (cmd.IndexCount != 0 || !meshEntry)
                        ? cmd.VertexOffset
                        : static_cast<int32_t>(meshEntry->vertexOffset);
                    cl->DrawIndexed(indexCount, cmd.InstanceCount,
                                    firstIndex, vertexOffset, cmd.FirstInstance);
                }
                else
                {
                    for (const auto& sub : cmd.SubDraws)
                    {
                        cl->DrawIndexed(sub.IndexCount, sub.InstanceCount,
                                        sub.FirstIndex, sub.VertexOffset, sub.FirstInstance);
                    }
                }
            }

            binder.EndPass(pass);
        });

    if (canResolveColor && drawPass.IsValid())
    {
        const Rendering::Passes::MsaaResolveViewBuffers resolveView = PipelineMsaaResolveViewBuffers(
            m_FrameOrchestrator.PipelineInstanceForFrame(frame), frame, viewId, m_DefaultPlaceholderBuffer);
        Rendering::Passes::AddMsaaColorResolvePassRG(frame, targets.Color, targets.Resolve, targets.BloomSampleDelta,
                                                     resolveView, names.ColorResolve.c_str());
    }
    return drawPass;
}

void RenderServices::RequestScreenSpaceShadowPipelines()
{
    if (!GetDevice())
        return;
    if (!m_ScreenSpaceShadows)
        m_ScreenSpaceShadows = std::make_unique<ScreenSpaceShadowPasses>(GetDevice());
    m_ScreenSpaceShadows->RequestPipelines();
}

} // namespace Engine::Renderer
} // namespace GameEngine
