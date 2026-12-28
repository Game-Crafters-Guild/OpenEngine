#include "Ocean/OceanForwardContributor.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanSurfaceMaterial.h"
#include "Ocean/OceanTypes.h"
#include "OceanRingMesh.h"
#include "OceanSurfaceMaterialInternal.h"

#include "Engine/Rendering/AntiAliasing.h"
#include "Engine/Rendering/DrawBindings.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/Utils/TextureUploadHelpers.h"
#include "Logger/Logger.h"
#include "AssetCore/GUID.h"

#include <array>
#include <cassert>
#include <cstring>

namespace GameEngine::Ocean
{

namespace
{
// Asset previews render isolated worlds and must never grow an ocean surface.
// Keyed on the view's declared PURPOSE, not its debug name — the old strcmp
// list had already rotted (one compared name matched no existing view).
bool IsAssetPreviewView(const ::GameEngine::Rendering::ViewDesc* view)
{
    return view && view->purpose == ::GameEngine::Rendering::ViewPurpose::EditorPreview;
}
} // namespace

OceanForwardContributor::OceanForwardContributor(
    OceanRenderFeature& feature, Engine::Renderer::RenderServices& renderServices)
    : m_Feature(feature)
    , m_RenderServices(renderServices)
    , m_ViewReleased(renderServices.Views().RegisterViewReleased(
          [this](::GameEngine::Rendering::ViewId viewId) { ReleaseView(viewId); }))
{
    // Do not inject the ocean into reflection-probe captures. The surface also
    // consumes those probes, so capturing it creates recursive self-reflection;
    // with a camera-following LOD mesh the six cube faces then expose different
    // ring boundaries as large wedges on the main ocean. This matches the
    // reference setup, where ocean tiles do not participate in light/reflection
    // probes. Planar reflections already exclude the ocean for the same reason.
}

OceanForwardContributor::ViewScratch& OceanForwardContributor::ScratchForView(::GameEngine::Rendering::ViewId viewId)
{
    return m_Scratch.GetOrInsert(viewId);
}

void OceanForwardContributor::ReleaseView(::GameEngine::Rendering::ViewId viewId)
{
    m_Scratch.Erase(viewId);
}

OceanForwardContributor::~OceanForwardContributor()
{
    if (!m_FallbackCascadeDevice)
        return;
    if (m_FallbackCascade.IsValid())
        m_FallbackCascadeDevice->DestroyTexture(m_FallbackCascade);
    if (m_FallbackCascadeSampler.IsValid())
        m_FallbackCascadeDevice->DestroySampler(m_FallbackCascadeSampler);
}

bool OceanForwardContributor::EnsureFallbackCascade(::GameEngine::Rendering::IDevice& device)
{
    if (m_FallbackCascade.IsValid() && m_FallbackCascadeSampler.IsValid())
        return true;

    m_FallbackCascadeDevice = &device;
    using namespace ::GameEngine::Rendering;
    // A retry after a failed sampler keeps the texture it made before.
    if (!m_FallbackCascade.IsValid())
    {
        TextureDesc d{};
        d.width = 1;
        d.height = 1;
        d.arrayLayers = 1;
        d.mipLevels = 1;
        d.format = static_cast<uint32>(TextureFormat::R16G16B16A16_FLOAT);
        d.usage = static_cast<uint32>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        d.flags = TextureCreateFlags::ForceArrayView;
        d.persistent = true;
        d.initialState = ResourceState::ShaderResource;
        d.debugName = "Ocean_FallbackCascade";
        m_FallbackCascade = device.CreateTexture(d);
        if (m_FallbackCascade.IsValid())
        {
            const uint16_t zeroTexel[4] = {0, 0, 0, 0};
            UploadTexture2D(&device, m_FallbackCascade, zeroTexel, 1, 1, sizeof(zeroTexel),
                            "Ocean_FallbackCascade_Upload");
        }
    }
    if (!m_FallbackCascadeSampler.IsValid())
        m_FallbackCascadeSampler =
            device.CreateSampler(SamplerDesc::MaterialLinearRepeat("Ocean_FallbackCascadeSampler"));
    return m_FallbackCascade.IsValid() && m_FallbackCascadeSampler.IsValid();
}

Engine::Renderer::Material* OceanForwardContributor::EnsureMaterial(Rendering::MaterialKeyword passKeywords,
                                                                    OceanSurfaceProgram program,
                                                                    bool compileOnWorker)
{
    const size_t index = OceanSurfaceRegistrationIndex(passKeywords, program);
    if (m_Materials[index])
        return m_Materials[index];
    if (m_MaterialInitAttempted[index])
        return nullptr;
    m_MaterialInitAttempted[index] = true;

    const GUID& guid = OceanSurfaceMaterialGuid(passKeywords, program);
    auto& registry = m_RenderServices.Materials().Registry();
    m_Materials[index] = registry.Find(guid);
    if (m_Materials[index])
        return m_Materials[index];

    const Rendering::MaterialKeyword surfacePassKeywords = passKeywords & kOceanSurfacePassKeywords;
    const Rendering::MaterialKeyword keywords =
        OceanSurfaceMaterialKeywords(Rendering::IsCompatShaderProfile()) | surfacePassKeywords;
    using CompileMode = Engine::Renderer::MaterialSystem::BaseCompileMode;
    m_Materials[index] = m_RenderServices.Materials().RegisterMaterialFromDocument(
        guid, BuildOceanSurfaceMaterialDocument(program), keywords,
        compileOnWorker ? CompileMode::Async : CompileMode::Synchronous);

    const bool heightFog = Rendering::HasKeyword(surfacePassKeywords, Rendering::MaterialKeyword::HeightFog);
    const bool reflectionSlices =
        Rendering::HasKeyword(surfacePassKeywords, Rendering::MaterialKeyword::SSSRNormalRoughness);
    const char* programName = program == OceanSurfaceProgram::Clipped ? "clipped " : "open ";
    if (!m_Materials[index])
    {
        Logger::Log::Error("OceanForwardContributor: failed to register the {}{}{}material", programName,
                           heightFog ? "height fog " : "", reflectionSlices ? "reflection slices " : "");
        return nullptr;
    }

    Logger::Log::Info("OceanForwardContributor: {}{}{}material registered; {}", programName,
                      heightFog ? "height fog " : "", reflectionSlices ? "reflection slices " : "",
                      compileOnWorker ? "its pipeline builds on a worker" : "its pipeline is built");
    return m_Materials[index];
}

const Rendering::CameraData* OceanForwardContributor::ViewCamera(Rendering::ViewId viewId) const
{
    const Rendering::ViewDesc* view = m_RenderServices.Views().FindViewDesc(viewId);
    return view && view->cameraId != 0 ? m_RenderServices.Views().FindCameraData(view->cameraId) : nullptr;
}

bool OceanForwardContributor::DrawsSurfaceInto(Rendering::ViewId viewId) const
{
    if (!m_Feature.IsInitialized() || !m_Feature.HasOcean())
        return false;
    if (IsAssetPreviewView(m_RenderServices.Views().FindViewDesc(viewId)))
        return false;
    // Never emit the surface into auxiliary ocean scene-capture views. The
    // reflection view must not recurse the ocean into its own mirror, and the
    // raster-depth view must not capture the water plane as seabed.
    if (m_Feature.GetPlanarReflection().IsReflectionView(viewId))
        return false;
    const auto rasterDepthViewId = m_Feature.GetRasterDepthCapture().GetCaptureViewId();
    if (rasterDepthViewId != 0 && viewId == rasterDepthViewId)
        return false;
    // The pipeline also declares a view without a camera. Such a view gets no surface: the surface
    // draws in the sector of its view's camera.
    if (!ViewCamera(viewId))
        return false;
    return m_Feature.GetGridVB().IsValid() && m_Feature.GetGridIB().IsValid() &&
           m_Feature.GetGridIndexCounts().back() != 0;
}

Rendering::GraphicsPipelineId OceanForwardContributor::SurfacePipelineId(Rendering::IDevice& device,
                                                                          const Engine::Renderer::Material& material,
                                                                          size_t index, bool twoSided)
{
    // The material's base pipeline has the standard mesh layout; ocean vertices carry local XZ, LOD
    // and skirt scale in one vec4. A material recompile drops both cached variants.
    const uint32_t materialVersion = material.GetVersion();
    if (m_PipelineMaterialVersions[index] != materialVersion)
    {
        m_OceanPipelineIds[index][0] = {};
        m_OceanPipelineIds[index][1] = {};
        m_PipelineMaterialVersions[index] = materialVersion;
    }

    auto& oceanPipelineId = m_OceanPipelineIds[index][twoSided ? 1 : 0];
    if (oceanPipelineId.IsValid())
        return oceanPipelineId;
    Rendering::GraphicsPipelineDesc gd;
    if (!device.CopyGraphicsPipeline(material.GetGraphicsPipelineId(), gd))
        return {};
    gd.VertexBindings = {{0, sizeof(float) * 4, 0}};
    gd.VertexAttributes = {{0, 0, Rendering::Format::R32G32B32A32_FLOAT, 0}};
    if (twoSided)
        gd.Rasterization.cullMode = Rendering::CullModeFlagBits::None;
    oceanPipelineId = device.InternGraphicsPipeline(std::move(gd));
    return oceanPipelineId;
}

bool OceanForwardContributor::BindsClipCascade() const
{
    return m_Feature.IsClipReady() && m_Feature.IsClipEnabled() && m_Feature.GetClip().HasSources();
}

OceanSurfaceProgram OceanForwardContributor::NeededProgram() const
{
    return NeededOceanSurfaceProgram(BindsClipCascade(), m_Feature.GetParams().DefaultClippingState);
}

OceanForwardContributor::SurfaceDraw OceanForwardContributor::SurfaceDrawOf(Rendering::IDevice& device,
                                                                            Rendering::MaterialKeyword passKeywords,
                                                                            OceanSurfaceProgram program, bool twoSided,
                                                                            bool compileOnWorker)
{
    SurfaceDraw draw{EnsureMaterial(passKeywords, program, compileOnWorker)};
    if (draw.Material)
        draw.Pipeline = SurfacePipelineId(device, *draw.Material, OceanSurfaceRegistrationIndex(passKeywords, program),
                                          twoSided);
    return draw;
}

OceanForwardContributor::SurfaceDraw OceanForwardContributor::ChooseSurfaceDraw(
    Rendering::IDevice& device, ViewScratch& scratch, Rendering::MaterialKeyword passKeywords,
    OceanSurfaceProgram program, bool twoSided, const std::optional<Rendering::PipelineFormatKey>& passFormats)
{
    // A device that builds requests on this thread is not asked ahead: each program builds when it first draws.
    if (!passFormats || !device.BuildsPipelineRequestsOffCallingThread())
        return SurfaceDrawOf(device, passKeywords, program, twoSided, false);

    // Asks for the pipeline's build when it is not built.
    const auto isBuilt = [&](const SurfaceDraw& draw)
    {
        return draw.Pipeline.IsValid() &&
               device.RequestGraphicsPipeline(draw.Pipeline, *passFormats) == Rendering::PipelineBuildState::Warm;
    };
    const OceanSurfaceProgram otherProgram =
        program == OceanSurfaceProgram::Open ? OceanSurfaceProgram::Clipped : OceanSurfaceProgram::Open;
    // The first draw registers both. The one it needs compiles here, so that frame draws water.
    const SurfaceDraw needed = SurfaceDrawOf(device, passKeywords, program, twoSided, false);
    const SurfaceDraw other = SurfaceDrawOf(device, passKeywords, otherProgram, twoSided, true);
    if (isBuilt(needed))
    {
        // One ask for each pipeline and format key. The device counts each lookup of a pipeline that still builds,
        // and its readers take such a frame for an incomplete one (IDevice::GetBuildingPipelineLookupCount).
        if (other.Pipeline.IsValid() &&
            (scratch.AheadPipeline != other.Pipeline || scratch.AheadFormats != *passFormats))
        {
            scratch.AheadPipeline = other.Pipeline;
            scratch.AheadFormats = *passFormats;
            device.RequestGraphicsPipeline(other.Pipeline, *passFormats);
        }
        return needed;
    }
    return isBuilt(other) || !needed.Pipeline.IsValid() ? other : needed;
}

bool OceanForwardContributor::RequestSurfacePipeline(Rendering::ViewId viewId, Rendering::MaterialKeyword passKeywords,
                                                     const Rendering::PipelineFormatKey& formats)
{
    Rendering::IDevice* device = m_RenderServices.GetDevice();
    if (!device || !DrawsSurfaceInto(viewId))
        return false;
    // The paused frame compiles nothing on the main thread. The surface pipelines are asked for on a
    // paused frame after the publish of their materials.
    const OceanSurfaceProgram neededProgram = NeededProgram();
    bool askedForNeeded = false;
    for (const OceanSurfaceProgram program : {OceanSurfaceProgram::Open, OceanSurfaceProgram::Clipped})
    {
        if (program != neededProgram && !device->BuildsPipelineRequestsOffCallingThread())
            continue;
        const SurfaceDraw draw =
            SurfaceDrawOf(*device, passKeywords, program, m_Feature.IsSurfaceUndersideVisible(viewId), true);
        if (!draw.Pipeline.IsValid())
            continue;
        device->RequestGraphicsPipeline(draw.Pipeline, formats);
        askedForNeeded |= program == neededProgram;
    }
    return askedForNeeded;
}

bool OceanForwardContributor::RequestBoundSurfacePipeline(Rendering::ViewId viewId,
                                                          const Rendering::PipelineFormatKey& formats)
{
    Rendering::IDevice* device = m_RenderServices.GetDevice();
    const ViewScratch* scratch = m_Scratch.Find(viewId);
    if (!device || !scratch || !scratch->SurfacePipeline.IsValid())
        return false;
    device->RequestGraphicsPipeline(scratch->SurfacePipeline, formats);
    return true;
}

bool OceanForwardContributor::BuildForwardCommand(
    Engine::Renderer::ForwardEmitContext& ctx, Rendering::MaterialKeyword passKeywords,
    const std::optional<Rendering::PipelineFormatKey>& passFormats, Engine::Renderer::DrawCommand& outCommand,
    std::span<const ::GameEngine::Rendering::RenderGraph::RGTexture>* outSampledCascades)
{
    const auto viewId = ctx.ViewId;
    if (!DrawsSurfaceInto(viewId))
        return false;

    auto* device = ctx.Device;
    if (!device)
        return false;

    // Two-sided only while this view's camera can see the underside: from above a height
    // field, a view ray meets a front face first. Overhanging choppy crests cull from above.
    // This controls culling only; the shader reads the Underwater flag for underside shading.
    const bool twoSided = m_Feature.IsSurfaceUndersideVisible(viewId);
    // The surface takes the height fog when its pass draws it, and writes the reflection slices
    // when its pass has them attached.
    const SurfaceDraw surface = ChooseSurfaceDraw(*device, ScratchForView(viewId), passKeywords, NeededProgram(),
                                                  twoSided, passFormats);
    if (!surface.Material || !surface.Pipeline.IsValid())
        return false;

    const uint32 frameIndex = ctx.FrameIndex;
    // The mirror is stamped with the render-graph frame it was produced in.
    const uint64 graphFrame = ctx.Frame ? ctx.Frame->FrameIndex() : OceanFrameStamp::kNever;

    const auto gridVB = m_Feature.GetGridVB();
    const auto gridIB = m_Feature.GetGridIB();

    // Refraction grab: bound only when the node grabbed this view in this frame
    // (a source colour and the copy or resolve package). When it declined, the surface
    // reads opaque — the flag stamped into the params buffer gates the shader.
    const bool refractionReady = ctx.Frame && m_Feature.GetSceneGrab().GetGrabTexture(viewId, *ctx.Frame).IsValid();

    // Seabed depth: bound + sampled only when the bake is ready AND at least one
    // depth content was supplied this frame. Otherwise the surface reads deep
    // water (the shallow/shoreline terms stay off), stamped via
    // SeabedDepthAvailable below.
    const bool seabedReady =
        m_Feature.IsSeabedDepthReady() && m_Feature.GetSeabedDepth().HasSeabeds();

    // Caustics modulate the grabbed scene colour, so they only contribute when
    // refraction is active. Gate on the texture being available (procedural OR a
    // user override) and the refraction grab being bound this frame.
    const bool causticsReady =
        (m_Feature.IsCausticsReady() || m_Feature.HasUserCausticsTexture()) && refractionReady;
    // A user-assigned caustics image overrides the procedural web. It has no encoded
    // R,G distortion channel, so the surface skips the distortion for it (flag).
    const bool causticsTextureReady = m_Feature.HasUserCausticsTexture() && refractionReady;

    // Flow: bound + sampled only when the bake is ready, the authored toggle is on,
    // AND at least one flow source was tagged this frame. Otherwise the surface
    // reads no flow (detail UVs stay stationary), stamped via FlowAvailable below.
    const bool flowReady = m_Feature.IsFlowReady() && m_Feature.IsFlowEnabled() &&
                           m_Feature.GetFlow().HasSources();

    // Dynamic waves: bound + sampled only while the sim is active this frame.
    // Once quiescent, the render node intentionally skips BeginFrame/dispatch;
    // sampling that stale camera-snapped cascade while panning makes the field
    // swim against the FFT surface. Stamped via DynamicWavesAvailable below.
    const bool dynWavesReady = m_Feature.IsDynWavesReady() && m_Feature.IsDynWavesEnabled() &&
                               !m_Feature.GetDynWaves().IsQuiescent();

    // Wave mask: bound + sampled only when at least one local wave override source
    // was tagged this frame. Otherwise the surface uses default multipliers (1,1).
    const bool waveMaskReady = m_Feature.IsWaveMaskReady() && m_Feature.GetWaveMask().HasSources();
    const uint32 localFFTReadyMask = m_Feature.GetLocalFFTReadyMaskForFrame(frameIndex);
    const bool localFFTReady = localFFTReadyMask != 0u;

    // Clip: bound + sampled only when the bake is ready, the authored toggle is on,
    // AND at least one clip source was tagged this frame. Otherwise the surface
    // reads the default clip state (solid), stamped via ClipAvailable below.
    const bool clipReady = BindsClipCascade();

    // Albedo: bound + sampled only when the bake is ready, the authored toggle is
    // on, AND at least one albedo source was tagged this frame. Otherwise the
    // surface keeps its base water colour, stamped via AlbedoAvailable below.
    const bool albedoReady = m_Feature.IsAlbedoReady() && m_Feature.IsAlbedoEnabled() &&
                             m_Feature.GetAlbedo().HasSources();

    // User foam-bubble texture: bound + sampled (in place of the analytic Worley)
    // whenever the component slot resolved to a valid texture this frame. With no
    // user texture the surface uses the procedural foam (user-controllable via the
    // OceanSurface foam parameters).
    const bool foamTextureReady = m_Feature.HasUserFoamTexture();
    // Planar reflections: bound + sampled when the authored toggle is on AND the
    // capture produced a reflection texture this frame. Otherwise the surface
    // reads the procedural sky dome (PlanarReflectionAvailable stays 0).
    const bool allowPlanarReflection =
        ctx.Purpose != Engine::Renderer::ForwardEmitPurpose::ReflectionProbeCapture;
    const OceanPlanarReflection::Mirror* planarReflection =
        allowPlanarReflection && m_Feature.GetParams().PlanarReflections != 0u
            ? m_Feature.GetPlanarReflection().Find(viewId)
            : nullptr;
    const bool planarReflectionReady = planarReflection && planarReflection->IsReady(graphFrame);

    // Combine cascade: currently only bound if a world-stable bake was scheduled.
    // Otherwise the surface sums the FFT cascades directly (CombineWavesAvailable 0).
    const bool combineReady = m_Feature.IsCombineReadyForFrame(frameIndex);

    // The surface draws in the frame of its view's sector: every XZ it reads is relative to that
    // sector's origin, and every anchor-frame layout and footprint below is moved into it.
    const ::GameEngine::Rendering::CameraData* camera = ViewCamera(viewId);
    assert(camera && "DrawsSurfaceInto refuses a view without a camera");
    if (!camera)
        return false;
    const OceanAnchor viewFrame = OceanCameraSector(*camera);

    // Per-view params live in the frame's upload ring (host-coherent, written
    // here at declare/emit time) — no per-view persistent buffer ring.
    if (!ctx.Frame)
        return false;
    const auto paramsAlloc = ctx.Frame->AllocUpload<OceanParamsGPU>();
    if (!paramsAlloc.Valid())
        return false;
    // Bound the draw from the CPU copy, before writing the upload ring.
    OceanParamsGPU params;
    m_Feature.FillViewParams(params, *camera, viewFrame, viewId, frameIndex, refractionReady,
                             seabedReady, causticsReady, flowReady, dynWavesReady, waveMaskReady, clipReady,
                             albedoReady, foamTextureReady, causticsTextureReady,
                             planarReflectionReady);
    params.NormalTextureAvailable = m_Feature.HasUserNormalTexture() ? 1u : 0u;
    params.RefractionDepthMatched =
        refractionReady && m_Feature.GetSceneGrab().IsDepthMatched(viewId, *ctx.Frame) ? 1u : 0u;

    const auto& counts = m_Feature.GetGridIndexCounts();
    const auto* aa = m_RenderServices.Views().FindViewAntiAliasing(viewId);
    // The registry holds the unjittered camera. Keep all rings if rasterization can move its edges.
    const bool jittered = aa && aa->Enabled && Engine::Renderer::IsJitteredAntiAliasingMode(aa->Mode);
    const uint32 indexCount = jittered
        ? counts.back()
        : OceanRingIndexCount(counts, params, *camera);
    *paramsAlloc.Ptr = params;

    using namespace Engine::Renderer;

    ViewScratch& scratch = ScratchForView(viewId);
    // The reflection slices add attachments that the view's world colour and depth key lacks.
    scratch.SurfacePipeline = Rendering::HasKeyword(passKeywords, Rendering::MaterialKeyword::SSSRNormalRoughness)
                                  ? Rendering::GraphicsPipelineId{}
                                  : surface.Pipeline;
    scratch.Buffers.clear();
    scratch.Buffers.push_back({HashStringId("OceanParamsBuffer"), paramsAlloc.Buffer,
                               paramsAlloc.Offset, static_cast<uint64_t>(sizeof(OceanParamsGPU))});

    uint64 materialBytes = 0;
    const auto materialUpload = m_Feature.UploadWaterMaterials(*ctx.Frame, viewFrame, materialBytes);
    if (!materialUpload.Valid())
        return false;
    scratch.Buffers.push_back(
        {HashStringId("OceanWaterMaterials"), materialUpload.Buffer, materialUpload.Offset, materialBytes});

    // Collect the RG import for each DYNAMIC cascade bound below, so the
    // consuming pass declares real sampled reads (layout transition + hazard
    // edge). Collection mirrors the bind conditions exactly — a texture is
    // declared iff it is bound.
    scratch.SampledRG.clear();
    auto collectRG = [&](auto&& importFn)
    {
        if (!ctx.Frame)
            return; // no frame stream — nothing to import into or declare
        const ::GameEngine::Rendering::RenderGraph::RGTexture t = importFn();
        if (t.IsValid())
            scratch.SampledRG.push_back(t);
    };

    // Bind the FFT displacement cascade array (sampled in the vertex modifier and
    // for the surface normal). The OceanParamsBuffer's FFTCascadeCount gates
    // whether the shader actually samples it.
    scratch.Textures.clear();
    // The fallback cascade completes the compat set-2 contract: the compat
    // shader profile declares displacement + foam unconditionally, and WebGPU
    // refuses a bind group with a declared entry unwritten. Sampling stays
    // gated by the availability flags either way.
    const bool haveFallbackCascade = EnsureFallbackCascade(*device);
    bool boundDisplacement = false;
    if (m_Feature.IsFFTReady())
    {
        const auto dispTex = m_Feature.GetDisplacementTexture();
        if (dispTex.IsValid())
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanDisplacement");
            tex.Texture = dispTex;
            tex.Sampler = m_Feature.GetDisplacementSampler();
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetFFT().ImportDisplacementRG(*ctx.Frame); });
            boundDisplacement = true;
        }
    }
    if (!boundDisplacement && haveFallbackCascade)
    {
        DrawBindings::TextureEntry tex{};
        tex.Name = HashStringId("uOceanDisplacement");
        tex.Texture = m_FallbackCascade;
        tex.Sampler = m_FallbackCascadeSampler;
        tex.ArrayIndex = 0;
        scratch.Textures.push_back(tex);
    }
    if (localFFTReady)
    {
        const auto localNames = std::array{
            HashStringId("uOceanLocalDisplacement0"),
            HashStringId("uOceanLocalDisplacement1"),
            HashStringId("uOceanLocalDisplacement2"),
            HashStringId("uOceanLocalDisplacement3"),
            HashStringId("uOceanLocalDisplacement4"),
            HashStringId("uOceanLocalDisplacement5"),
            HashStringId("uOceanLocalDisplacement6"),
            HashStringId("uOceanLocalDisplacement7")};
        for (uint32 stream = 0; stream < kMaxOceanLocalFFTStreams; ++stream)
        {
            if ((localFFTReadyMask & (1u << stream)) == 0u)
                continue;
            const auto localDispTex = m_Feature.GetLocalDisplacementTexture(stream);
            if (!localDispTex.IsValid())
                continue;
            DrawBindings::TextureEntry tex{};
            tex.Name = localNames[stream];
            tex.Texture = localDispTex;
            tex.Sampler = m_Feature.GetLocalDisplacementSampler(stream);
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetLocalFFT(stream).ImportDisplacementRG(*ctx.Frame); });
        }
        if (waveMaskReady)
        {
            const auto localMaskNames = std::array{
                HashStringId("uOceanLocalFFTMask0"),
                HashStringId("uOceanLocalFFTMask1")};
            for (uint32 page = 0u; page < kOceanLocalFFTMaskPages; ++page)
            {
                const auto localFFTMaskTex = m_Feature.GetWaveMask().GetLocalFFTMaskTexture(page);
                if (!localFFTMaskTex.IsValid())
                    continue;
                DrawBindings::TextureEntry tex{};
                tex.Name = localMaskNames[page];
                tex.Texture = localFFTMaskTex;
                tex.Sampler = m_Feature.GetWaveMaskSampler();
                tex.ArrayIndex = 0;
                scratch.Textures.push_back(tex);
                collectRG([&] { return m_Feature.GetWaveMask().ImportLocalFFTMaskRG(*ctx.Frame, page); });
            }
        }
    }

    // Bind the simulated foam cascade (set 2 binding 3) and the layout of every
    // camera-snapped cascade the surface samples (set 2 binding 4, one layout per
    // cascade). Each sim snaps on its own schedule (a bake whenever it is
    // considered, the foam and dynamic waves only on the frames they step), so
    // each texture is sampled with the layout it was written with. The layout
    // UBO is ALWAYS bound; a cascade whose sim is not running keeps LodCount 0,
    // which its sample helper reads as unavailable (without the UBO the binder's
    // fallback would feed a garbage LodCount). The foam texture itself binds only
    // when ready (the default-slot fallback covers the unbound case exactly like
    // uOceanDisplacement).
    bool boundFoam = false;
    if (m_Feature.IsFoamReady())
    {
        const auto foamTex = m_Feature.GetFoamTexture();
        if (foamTex.IsValid())
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanFoam");
            tex.Texture = foamTex;
            tex.Sampler = m_Feature.GetFoamSampler();
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetFoamSim().ImportWriteRG(*ctx.Frame); });
            boundFoam = true;
        }
    }
    if (!boundFoam && haveFallbackCascade)
    {
        // Completes the compat set-2 contract (see uOceanDisplacement above);
        // LodCount 0 in the layout keeps every foam sample on its fallback path.
        DrawBindings::TextureEntry tex{};
        tex.Name = HashStringId("uOceanFoam");
        tex.Texture = m_FallbackCascade;
        tex.Sampler = m_FallbackCascadeSampler;
        tex.ArrayIndex = 0;
        scratch.Textures.push_back(tex);
    }
    OceanRenderFeature::SampledCascadeAvailability available{};
    available[OceanSampledCascade::Foam] = boundFoam;
    available[OceanSampledCascade::SeabedDepth] = seabedReady;
    available[OceanSampledCascade::Flow] = flowReady;
    available[OceanSampledCascade::DynWaves] = dynWavesReady;
    available[OceanSampledCascade::WaveMask] = waveMaskReady;
    available[OceanSampledCascade::Clip] = clipReady;
    available[OceanSampledCascade::Albedo] = albedoReady;
    if (const auto layoutAlloc = ctx.Frame->AllocUpload<OceanSampledCascadeLayoutsGPU>();
        layoutAlloc.Valid())
    {
        *layoutAlloc.Ptr = m_Feature.SampledCascadeLayouts(available, viewFrame);
        scratch.Buffers.push_back({HashStringId("OceanCascadeLayout"), layoutAlloc.Buffer,
                                   layoutAlloc.Offset,
                                   static_cast<uint64_t>(sizeof(OceanSampledCascadeLayoutsGPU))});
    }

    // Combined displacement cascade (set 2 binding 14) + its own snapped layout (set
    // 2 binding 15). Bound only when a stable combine bake was scheduled; otherwise
    // the binder's default-slot fallback covers the off case. The layout UBO is
    // always bound (zeroed LodCount when off) so the binder never feeds garbage. The
    // shader gates the path on uCombineWavesAvailable (stamped in UploadParams).
    if (combineReady)
    {
        const auto combTex = m_Feature.GetCombineSim().GetTexture();
        if (combTex.IsValid())
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanCombinedDisplacement");
            tex.Texture = combTex;
            tex.Sampler = m_Feature.GetCombineSim().GetSampler();
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetCombineSim().ImportRG(*ctx.Frame); });
        }
    }
    OceanCascadeLayoutGPU combineLayout{};
    if (combineReady)
        combineLayout = m_Feature.GetCombineSim().LayoutInAnchor(viewFrame);
    if (const auto combineAlloc = ctx.Frame->AllocUpload<OceanCascadeLayoutGPU>();
        combineAlloc.Valid())
    {
        *combineAlloc.Ptr = m_Feature.ClampCascadeLayout(combineLayout);
        scratch.Buffers.push_back({HashStringId("OceanCombineCascadeLayout"), combineAlloc.Buffer,
                                   combineAlloc.Offset,
                                   static_cast<uint64_t>(sizeof(OceanCascadeLayoutGPU))});
    }

    // Scene-colour grab (set 2 binding 5): the opaque scene snapshot the surface
    // refracts. Bound only when ready; the shader's RefractionAvailable flag (set
    // above) gates the sample, so the binder's default-slot fallback covers the
    // unbound case exactly like uOceanDisplacement / uOceanFoam.
    if (refractionReady)
    {
        const auto grabTex = m_Feature.GetSceneGrab().GetGrabTexture(viewId, *ctx.Frame);
        if (grabTex.IsValid())
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanSceneColor");
            tex.Texture = grabTex;
            tex.Sampler = m_Feature.GetSceneGrab().GetSampler();
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetSceneGrab().GetGrabTextureRG(viewId, *ctx.Frame); });
        }
    }

    // Sea-floor depth cascade (set 2 binding 6): the top-down seabed depth the
    // surface reads for the shallow-water colour + shoreline foam. Bound only when
    // ready + a seabed is present; the shader's SeabedDepthAvailable flag (set
    // above) gates the sample, so the binder's default-slot fallback covers the
    // unbound case exactly like uOceanDisplacement / uOceanFoam.
    if (seabedReady)
    {
        const auto depthTex = m_Feature.GetSeabedDepthTexture();
        if (depthTex.IsValid())
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanSeabedDepth");
            tex.Texture = depthTex;
            tex.Sampler = m_Feature.GetSeabedDepthSampler();
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetSeabedDepth().ImportRG(*ctx.Frame); });
        }
    }

    // Procedural caustics (set 2 binding 7): the underwater light-focusing web the
    // surface multiplies into the refracted scene colour. Bound only when ready +
    // refraction is active; the shader's CausticsAvailable flag (set above) gates
    // the sample, so the binder's default-slot fallback covers the unbound case
    // exactly like the other ocean sim textures.
    if (causticsReady)
    {
        // A user-assigned caustics image (if any) overrides the procedural web on the
        // same uOceanCaustics slot; otherwise the procedural texture is bound.
        const auto userCaustics = m_Feature.GetUserCausticsTexture();
        const auto causticsTex = userCaustics.IsValid() ? userCaustics : m_Feature.GetCausticsTexture();
        if (causticsTex.IsValid())
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanCaustics");
            tex.Texture = causticsTex;
            tex.Sampler = userCaustics.IsValid() ? m_Feature.GetUserCausticsSampler()
                                                 : m_Feature.GetCausticsSampler();
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
        }
    }

    // User foam-bubble texture (set 2 binding 12): the optional whitecap/bubble image
    // the surface samples for the foam dissolve instead of the analytic Worley. Bound
    // only when the component slot resolved; the shader's FoamTextureAvailable flag
    // gates the sample, so the binder's default-slot fallback covers the unbound case.
    if (m_Feature.HasUserNormalTexture())
    {
        DrawBindings::TextureEntry tex{};
        tex.Name = HashStringId("uOceanDetailNormal");
        tex.Texture = m_Feature.GetUserNormalTexture();
        tex.Sampler = m_Feature.GetUserFoamSampler();
        tex.ArrayIndex = 0;
        scratch.Textures.push_back(tex);
    }
    if (foamTextureReady)
    {
        DrawBindings::TextureEntry tex{};
        tex.Name = HashStringId("uOceanFoamBubble");
        tex.Texture = m_Feature.GetUserFoamTexture();
        tex.Sampler = m_Feature.GetUserFoamSampler();
        tex.ArrayIndex = 0;
        scratch.Textures.push_back(tex);
    }

    // Planar reflection capture (set 2 binding 13): the mirrored opaque scene the
    // surface samples in place of the procedural sky dome. Bound only when ready;
    // the shader's PlanarReflectionAvailable flag (set above) gates the sample, so
    // the binder's default-slot fallback covers the unbound case.
    if (planarReflectionReady)
    {
        DrawBindings::TextureEntry tex{};
        tex.Name = HashStringId("uOceanReflection");
        tex.Texture = planarReflection->ColorTexture;
        tex.Sampler = m_Feature.GetPlanarReflection().GetSampler();
        tex.ArrayIndex = 0;
        scratch.Textures.push_back(tex);
        collectRG([&] { return m_Feature.GetPlanarReflection().ImportForSampling(*ctx.Frame, viewId); });
    }

    // Image-based lighting: ocean uses an interned custom grid pipeline, so it
    // does not get recompiled through the ordinary per-draw world-pass variant
    // path. Bind the shared IBL resources directly under the same reflected names
    // as RenderServices so the ocean can match the active sky/environment.
    auto& ibl = m_RenderServices.EnsureFeature<Engine::Renderer::ImageBasedLightingFeature>();
    if (!ibl.IsInitialized())
        ibl.Initialize(device);
    if (ibl.IsInitialized())
    {
        if (auto* sky = m_RenderServices.GetFeature<Engine::Renderer::SkyRenderFeature>();
            sky && sky->HasActiveSettings())
        {
            ibl.SetIblIntensity(sky->GetSettings().iblIntensity);
        }
        if (auto* iblSource = ibl.GetEnvironmentSource(); !iblSource || iblSource->InputDigest() == 0)
            ibl.SetIblIntensity(0.0f);
        const auto envBuffer = ibl.UploadEnvData(device);

        const auto cubeSampler = ibl.GetCubeSampler();
        const auto lutSampler = ibl.GetLutSampler();
        if (cubeSampler.IsValid())
        {
            if (const auto irradiance = ibl.GetIrradianceCube(); irradiance.IsValid())
            {
                DrawBindings::TextureEntry tex{};
                tex.Name = HashStringId("ge_irradianceCube");
                tex.Texture = irradiance;
                tex.Sampler = cubeSampler;
                scratch.Textures.push_back(tex);
            }
            if (const auto prefilter = ibl.GetPrefilterCube(); prefilter.IsValid())
            {
                DrawBindings::TextureEntry tex{};
                tex.Name = HashStringId("ge_prefilterCube");
                tex.Texture = prefilter;
                tex.Sampler = cubeSampler;
                scratch.Textures.push_back(tex);
            }
        }
        if (lutSampler.IsValid())
        {
            if (const auto brdfLut = ibl.GetBrdfLut(); brdfLut.IsValid())
            {
                DrawBindings::TextureEntry tex{};
                tex.Name = HashStringId("ge_brdfLUT");
                tex.Texture = brdfLut;
                tex.Sampler = lutSampler;
                scratch.Textures.push_back(tex);
            }
        }
        if (envBuffer.IsValid())
            scratch.Buffers.push_back({HashStringId("Env"), envBuffer, 0u, 0u});
    }

    // The per-view accumulated field is declared after the engine shadow pass.
    const auto shadowInfo = ctx.Frame->AllocUpload<OceanShadowSamplingGPU>();
    if (shadowInfo.Valid())
    {
        const bool ready =
            m_Feature.GetShadows().FillSampling(viewId, ctx.Frame->FrameIndex(), *shadowInfo.Ptr);
        scratch.Buffers.push_back({HashStringId("OceanShadowInfo"), shadowInfo.Buffer, shadowInfo.Offset,
                                   sizeof(OceanShadowSamplingGPU)});
        if (ready)
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanShadows");
            tex.Texture = m_Feature.GetShadows().GetTexture(viewId);
            tex.Sampler = m_Feature.GetShadows().GetSampler();
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetShadows().ImportRG(*ctx.Frame, viewId); });
        }
    }

    // Flow cascade (set 2 binding 8): the horizontal current the surface reads to
    // scroll its detail-normal UVs (the foam sim advects by it separately). Bound
    // only when ready + the toggle is on + a source is present; the shader's
    // FlowAvailable flag (set above) gates the sample, so the binder's default-slot
    // fallback covers the unbound case exactly like the other ocean sim textures.
    if (flowReady)
    {
        const auto flowTex = m_Feature.GetFlowTexture();
        if (flowTex.IsValid())
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanFlow");
            tex.Texture = flowTex;
            tex.Sampler = m_Feature.GetFlowSampler();
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetFlow().ImportRG(*ctx.Frame); });
        }
    }

    // Dynamic-wave cascade (set 2 binding 9): the interactive (height, velocity)
    // state the surface reads for the displacement add (vertex) + normal fold
    // (fragment). Bound only when the same frame scheduled the sim; the shader's
    // DynamicWavesAvailable flag (set above) gates the sample, so the binder's
    // default-slot fallback covers the unbound case.
    if (dynWavesReady)
    {
        const auto dynTex = m_Feature.GetDynWavesTexture();
        if (dynTex.IsValid())
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanDynWaves");
            tex.Texture = dynTex;
            tex.Sampler = m_Feature.GetDynWavesSampler();
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetDynWaves().ImportWriteRG(*ctx.Frame); });
        }
    }

    // Wave-mask cascade (set 2 binding 16): local wave-weight/chop multipliers
    // baked from water-body wave overrides. Bound only when a source exists; the
    // shader's WaveMaskAvailable flag gates sampling and otherwise returns (1,1,0,0).
    if (waveMaskReady)
    {
        const auto maskTex = m_Feature.GetWaveMaskTexture();
        if (maskTex.IsValid())
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanWaveMask");
            tex.Texture = maskTex;
            tex.Sampler = m_Feature.GetWaveMaskSampler();
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetWaveMask().ImportMaskRG(*ctx.Frame); });
        }
    }

    // Clip cascade (set 2 binding 10): the surface clip state the surface reads to
    // discard fragments inside cut holes. Bound only when ready + the toggle is on +
    // a source is present; the shader's ClipAvailable flag (set above) gates the
    // sample, so the binder's default-slot fallback covers the unbound case exactly
    // like the other ocean sim textures.
    if (clipReady)
    {
        const auto clipTex = m_Feature.GetClipTexture();
        if (clipTex.IsValid())
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanClip");
            tex.Texture = clipTex;
            tex.Sampler = m_Feature.GetClipSampler();
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetClip().ImportRG(*ctx.Frame); });
        }
    }

    // Albedo cascade (set 2 binding 11): the surface paint the surface blends into
    // baseColor before lighting + under foam. Bound only when ready + the toggle is
    // on + a source is present; the shader's AlbedoAvailable flag (set above) gates
    // the sample, so the binder's default-slot fallback covers the unbound case.
    if (albedoReady)
    {
        const auto albedoTex = m_Feature.GetAlbedoTexture();
        if (albedoTex.IsValid())
        {
            DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("uOceanAlbedo");
            tex.Texture = albedoTex;
            tex.Sampler = m_Feature.GetAlbedoSampler();
            tex.ArrayIndex = 0;
            scratch.Textures.push_back(tex);
            collectRG([&] { return m_Feature.GetAlbedo().ImportRG(*ctx.Frame); });
        }
    }

    DrawBindings drawBindings{};
    drawBindings.Buffers = scratch.Buffers;
    drawBindings.Textures = scratch.Textures;

    outCommand = {};
    outCommand.InternedPipeline = surface.Pipeline;
    outCommand.Material = surface.Material;
    outCommand.VertexFlags = Rendering::VertexAttributeFlags::None;
    outCommand.PassKeywords = passKeywords;
    outCommand.Geometry.AltGeom = {gridVB, gridIB, Rendering::IndexType::Uint32};
    outCommand.IndexCount = indexCount;
    outCommand.InstanceCount = 1;
    outCommand.FirstIndex = 0;
    outCommand.FirstInstance = 0;
    outCommand.VertexOffset = 0;
    outCommand.Bindings = drawBindings;
    if (outSampledCascades)
        *outSampledCascades = scratch.SampledRG;
    return true;
}

} // namespace GameEngine::Ocean
