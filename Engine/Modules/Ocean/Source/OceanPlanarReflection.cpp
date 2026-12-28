#include "Ocean/OceanPlanarReflection.h"

#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanClipSim.h"
#include "Ocean/OceanFrameStamp.h"
#include "Ocean/OceanRenderFeature.h"

#include "Engine/Rendering/HeightFogParamsUBO.h"
#include "Engine/Rendering/Pipeline/ForwardFogKeywords.h"
#include "Engine/Rendering/Pipeline/Nodes/HeightFogParamsUploadNode.h"
#include "Engine/Rendering/Pipeline/Nodes/SkyRenderNode.h"
#include "Engine/Rendering/Pipeline/Nodes/ViewParamsUploadNode.h"
#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3Int.h"
#include "Rendering/Camera/CameraDerivation.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Core/CullingStrategy.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Core/ViewParamsLayout.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <glm/gtc/matrix_access.hpp>
#include <limits>
#include <optional>

namespace GameEngine::Ocean
{

using namespace ::GameEngine::Rendering;
namespace RG = ::GameEngine::Rendering::RenderGraph;

namespace
{
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector4;

bool HasProjection(const CameraData& camera)
{
    return camera.proj[0][0] != 0.0f || camera.proj[1][1] != 0.0f;
}

// Scaled reflection colour: HDR so reflected highlights survive the Fresnel
// blend, with alpha as coverage (0 where nothing drew -> sky-dome fallback).
constexpr TextureFormat kReflectionColorFormat = TextureFormat::R16G16B16A16_FLOAT;

constexpr float kReflectionClipBiasMeters = 0.02f;

float SignNonZero(float value)
{
    return (value >= 0.0f) ? 1.0f : -1.0f;
}

// `view` takes points of one frame (the mirror's relative frame) and `seaLevel` is the water height in it.
Matrix4x4 MakeReverseZObliqueProjection(const Matrix4x4& projection,
                                        const Matrix4x4& view,
                                        float seaLevel)
{
    using GameEngine::Mathematics::Inverse;
    using GameEngine::Mathematics::Transpose;

    // Keep only geometry that was above the original water plane. The reflection
    // view contains a mirror in its view matrix, so transforming this plane
    // into that view space gives a down-facing plane; points that were above the
    // sea still evaluate positive after the mirrored view transform.
    const float clipY = seaLevel + kReflectionClipBiasMeters;
    const Vector4 worldClipPlane(0.0f, 1.0f, 0.0f, -clipY);
    Vector4 viewClipPlane = Transpose(Inverse(view)).Transform(worldClipPlane);

    const float planeLenSq =
        viewClipPlane.x * viewClipPlane.x + viewClipPlane.y * viewClipPlane.y +
        viewClipPlane.z * viewClipPlane.z;
    if (planeLenSq <= 1e-8f)
        return projection;

    Matrix4x4 oblique = projection;
    const glm::mat4& p = projection.GetGLM();
    const glm::vec4 row3 = glm::row(p, 3);

    // Reverse-Z, depth [0,1]: near is (row3 - row2), far is row2. Replace the
    // near plane with the sea clip plane while keeping the opposite far corner on
    // the far plane. This is the D3D/Vulkan reverse-Z variant of oblique near-
    // plane clipping; the usual OpenGL row replacement is not correct here.
    const glm::vec4 qClip(SignNonZero(viewClipPlane.x), SignNonZero(viewClipPlane.y),
                          0.0f, 1.0f);
    const glm::vec4 qView = Inverse(projection).GetGLM() * qClip;
    const glm::vec4 plane(viewClipPlane.x, viewClipPlane.y, viewClipPlane.z,
                          viewClipPlane.w);
    const float denom = glm::dot(plane, qView);
    if (std::fabs(denom) <= 1e-6f)
        return projection;

    const glm::vec4 scaledPlane = plane * (glm::dot(row3, qView) / denom);
    const glm::vec4 newRow2 = row3 - scaledPlane;
    oblique[0][2] = newRow2.x;
    oblique[1][2] = newRow2.y;
    oblique[2][2] = newRow2.z;
    oblique[3][2] = newRow2.w;

    return oblique;
}

// Publishes the mirror view's own ViewParams and, when the declaring view draws height fog, that fog from
// the water plane up: the reflection carries the haze between the water and the reflected point, and the
// water surface adds the haze in front of it. Returns the fog's pass keyword.
MaterialKeyword PublishMirrorViewBuffers(Engine::Renderer::Pipeline::ViewDeclare& d,
                                         const OceanPlanarReflection::Mirror& mirror, float seaLevel,
                                         uint32_t width, uint32_t height)
{
    namespace Pipeline = Engine::Renderer::Pipeline;
    Engine::Renderer::RenderServices& services = d.Services;
    const Engine::Renderer::PostProcessSettings& post =
        services.GetEffectivePostProcessSettings(d.View.id, d.View.worldId);

    ViewParamsUBO viewParams{};
    if (!Pipeline::Nodes::ViewParamsUploadNode::Build(d.Frame, services, mirror.ViewId, width, height, width, post,
                                                      viewParams))
        return MaterialKeyword::None;
    // The mirror draws with the declaring view's sky light keyword, so it takes that view's share as well.
    viewParams.ge_skyLight[0] = Pipeline::Nodes::DecideViewSkyLightShare(services, d.View.id);
    auto viewAlloc = d.Frame.AllocUpload<ViewParamsUBO>();
    if (!viewAlloc.Valid())
        return MaterialKeyword::None;
    *viewAlloc.Ptr = viewParams;
    d.PublishBufferForView(mirror.ViewId, Pipeline::Names::Res::ViewParams,
                           {viewAlloc.Buffer, viewAlloc.Offset, sizeof(ViewParamsUBO), {}});

    const MaterialKeyword fog = Pipeline::HeightFogPassKeyword(d);
    if (fog == MaterialKeyword::None)
        return fog;
    const CameraData* camera = services.Views().FindCameraData(mirror.CameraId);
    Engine::Renderer::HeightFogParamsUBO fogParams{};
    Pipeline::Nodes::HeightFogParamsUploadNode::Build(services, d.View.id, post, camera, fogParams);
    Engine::Renderer::SetHeightFogStartPlane(
        seaLevel, camera ? Engine::Renderer::CameraRenderOriginSector(*camera) : Mathematics::Vector3Int{}, fogParams);
    auto fogAlloc = d.Frame.AllocUpload<Engine::Renderer::HeightFogParamsUBO>();
    if (!fogAlloc.Valid())
        return MaterialKeyword::None;
    *fogAlloc.Ptr = fogParams;
    const Engine::Renderer::Pipeline::PipelineBufferBindingRG mirrorFog{
        fogAlloc.Buffer, fogAlloc.Offset, sizeof(Engine::Renderer::HeightFogParamsUBO), {}};
    d.PublishBufferForView(mirror.ViewId, Pipeline::Names::Res::HeightFogParams, mirrorFog);
    Pipeline::Nodes::SkyRenderNode::PatchHeightFogParamsWithSkyHorizonMean(d, mirror.ViewId, mirrorFog);
    return fog;
}

struct MirrorDrawPlanes
{
    using Vector3 = Mathematics::Vector3;

    Vector3 Right, Up, Center, W;
    float HeightAbove, Wave, HorizontalDisplacement;
    uint32 Width, Height;
    Vector3 Best{};
    float Lowest = 0.0f;

    void Consider(Vector3 inward, float offset)
    {
        offset -= HorizontalDisplacement;
        inward.y = -offset / (offset >= 0.0f ? HeightAbove + Wave : HeightAbove - Wave);
        const float dx = std::abs(Vector3::Dot(inward, Right));
        const float dy = std::abs(Vector3::Dot(inward, Up));
        // WaterPlanarReflection bends by up to 0.05 UV (= 0.1 NDC). Allow two more texels on
        // each axis for bilinear taps and subpixel coverage. The lookup removes the main TAA jitter.
        const float pad = dx * (0.1f + 4.0f / Width) + dy * (0.1f + 4.0f / Height);
        const Vector3 normal = (inward + W * pad).NormalizeOrZero();
        const float minimum = Vector3::Dot(normal, Center) - std::abs(Vector3::Dot(normal, Right)) -
                              std::abs(Vector3::Dot(normal, Up));
        if (minimum < Lowest)
        {
            Lowest = minimum;
            Best = normal;
        }
    }
};
} // namespace

OceanPlanarReflection::~OceanPlanarReflection()
{
    // The reflection views and cameras live in the RenderServices registry, which outlives this member. The
    // view-released handler goes first, so the mirror view releases below do not call back into this object.
    m_ViewReleased.Reset();
    for (auto& [viewId, mirror] : m_MirrorsByView)
        ReleaseMirror(*mirror);
    m_MirrorsByView.Clear();
    if (m_Device && m_Sampler.IsValid())
        m_Device->DestroySampler(m_Sampler);
}

void OceanPlanarReflection::ReleaseMirror(Mirror& mirror)
{
    if (m_Device && mirror.ColorTexture.IsValid())
        m_Device->DestroyTexture(mirror.ColorTexture);
    mirror.ColorTexture = {};
    if (!m_RenderServices)
        return;
    if (mirror.ViewId != 0)
        m_RenderServices->Views().ReleaseView(mirror.ViewId);
    if (mirror.CameraId != 0)
        m_RenderServices->Views().ReleaseCamera(mirror.CameraId);
    mirror.ViewId = 0;
    mirror.CameraId = 0;
}

void OceanPlanarReflection::ReleaseView(ViewId viewId)
{
    std::unique_ptr<Mirror>* slot = m_MirrorsByView.Find(viewId);
    if (!slot)
        return;
    // The release of the mirror's view below calls ReleaseView again with an id that keys no mirror.
    std::unique_ptr<Mirror> mirror = std::move(*slot);
    m_MirrorsByView.Erase(viewId);
    if (mirror)
        ReleaseMirror(*mirror);
}

const OceanPlanarReflection::Mirror* OceanPlanarReflection::Find(ViewId viewId) const
{
    const auto* mirror = m_MirrorsByView.Find(viewId);
    return mirror ? mirror->get() : nullptr;
}

void OceanPlanarReflection::AppendMirrorCullView(ViewId source, const CameraData& sourceCamera, float seaLevel,
                                                 std::vector<Engine::Renderer::ViewRegistry::DerivedCullView>& out) const
{
    const Mirror* mirror = Find(source);
    if (mirror == nullptr || mirror->ViewId == 0)
        return;
    // DeclareForView declines a camera without a projection; so does the cull.
    if (!HasProjection(sourceCamera))
        return;
    out.push_back({mirror->ViewId, MakeMirroredCamera(sourceCamera, seaLevel)});
}

void OceanPlanarReflection::EnsureCullViewProvider(Engine::Renderer::ViewRegistry& views,
                                                   Engine::Renderer::ViewRegistry::DerivedCullViewProvider provider)
{
    if (!m_CullViewProvider)
        m_CullViewProvider = views.RegisterDerivedCullViews(std::move(provider));
}

bool OceanPlanarReflection::IsReflectionView(ViewId viewId) const
{
    if (viewId == 0)
        return false;
    for (const auto& [mainViewId, mirror] : m_MirrorsByView)
        if (mirror->ViewId == viewId)
            return true;
    return false;
}

CameraData OceanPlanarReflection::MakeMirroredCamera(const CameraData& main, float seaLevel)
{
    using GameEngine::Mathematics::Matrix4x4;

    // Rebuild the main view matrix (column-major, matches Matrix4x4/glm storage).
    Matrix4x4 viewM = main.view;
    Matrix4x4 projM = main.proj;

    // Householder reflection across the plane y = seaLevel: (x, y, z) -> (x,
    // 2*sea - y, z). Column-major, column-vector convention (M * p): column 1's
    // y component negates, column 3 carries the +2*sea translation.
    Matrix4x4 mirror; // identity
    mirror[1][1] = -1.0f;
    mirror[3][1] = 2.0f * seaLevel;

    // Reflect the world, THEN view it with the main camera: view' = view * mirror.
    const Matrix4x4 reflView = viewM * mirror;

    CameraData out{};
    out.view = reflView;
    out.proj = projM;
    out.viewProj = projM * reflView;
    out.cameraPos.w = main.cameraPos.w;
    const Mathematics::WorldPosition mainEye = Engine::Renderer::CameraEye(main);
    const Mathematics::WorldPosition mirrorEye{mainEye.X, 2.0 * static_cast<float64>(seaLevel) - mainEye.Y,
                                               mainEye.Z};
    Engine::Renderer::SetCameraEye(out, mirrorEye);

    // The clip plane goes to view space through viewRel, so its height is relative to the mirror's render origin.
    // At sector (0,0,0) viewRel is view and the height is seaLevel, bit for bit.
    const float64 originY =
        static_cast<float64>(Engine::Renderer::CameraRenderOriginSector(out).y) * Mathematics::kWorldSectorSize;
    out.proj = MakeReverseZObliqueProjection(projM, out.viewRel, static_cast<float>(seaLevel - originY));
    out.viewProj = out.proj * reflView;
    Engine::Renderer::SetCameraEye(out, mirrorEye);
    return out;
}

// The global mesh cull runs before DeclareForView updates the mirror camera.
// Resolve the source by view id each frame, including after a camera switch.
class OceanPlanarReflection::MirrorCull final : public ICullingStrategy
{
public:
    MirrorCull(Engine::Renderer::RenderServices& services, ViewId source)
        : m_Services(services), m_Source(source)
    {
    }

    void ScheduleCulling(const ViewCullingContext& ctx) override
    {
        const auto& views = m_Services.Views();
        const ViewDesc* source = views.FindViewDesc(m_Source);
        const CameraData* camera = source ? views.FindCameraData(source->cameraId) : nullptr;
        const auto* ocean = m_Services.GetFeature<OceanRenderFeature>();
        if (!ctx.CullingPipeline || !ocean || !camera || !HasProjection(*camera))
            return;

        const CameraData mirror = MakeMirroredCamera(*camera, ocean->GetParams().SeaLevel);
        const CameraDerivedData derived = DeriveCameraData(mirror, views.FindCameraRanges(source->cameraId));
        ViewCullingInput input = MakeViewCullingInput(ctx);
        input.viewMatrix = mirror.viewRel;
        input.projMatrix = derived.ProjMatrix;
        input.viewProjMatrix = mirror.viewProjRel;
        ExtractFrustumPlanes(mirror.viewProjRel, input.frustumPlanes);
        input.originSector = Engine::Renderer::CameraRenderOriginSector(mirror);
        input.cameraForward = derived.Forward;
        input.nearPlane = derived.NearPlane;
        input.farPlane = derived.FarPlane;
        ctx.CullingPipeline->SubmitView(input);
    }

private:
    Engine::Renderer::RenderServices& m_Services;
    ViewId m_Source;
};

void OceanPlanarReflection::EnsureView(Engine::Renderer::RenderServices& rs, Mirror& mirror, ViewId source,
                                       RenderLayerMask renderLayerMask, uint64_t worldId)
{
    if (mirror.ViewId != 0)
        return;
    mirror.CameraId = rs.Views().AllocateCamera(mirror.Name.c_str());
    mirror.ViewId = rs.Views().AllocateView(mirror.Name.c_str(), mirror.CameraId, ViewPurpose::UtilityCapture,
                                            ViewParticipation::OnDemand);
    // Skip the active pipeline (we drive the world pass ourselves), but keep the
    // main view's mask + world so extraction still feeds the scene to this view.
    rs.Views().SetViewActiveRenderPipeline(mirror.ViewId, false);
    rs.Views().SetViewSchedulesOwnScatter(mirror.ViewId);
    // Standalone captures supply their own plane directly to DeclareForView.
    if (auto* ocean = rs.GetFeature<OceanRenderFeature>(); ocean && &ocean->GetPlanarReflection() == this)
        rs.Views().SetViewCullingStrategy(mirror.ViewId, std::make_shared<MirrorCull>(rs, source));
    rs.Views().SetViewRenderLayerMask(mirror.ViewId, renderLayerMask);
    rs.Views().SetViewWorldId(mirror.ViewId, worldId);
    // Mirror matrix flips winding -> flip the world-pass viewport Y to keep the
    // baked front face correct (the surface flips V on sample to compensate).
    rs.Views().SetViewWorldPassFlipY(mirror.ViewId, true);
}

bool OceanPlanarReflection::EnsureColorTexture(IDevice& device, Mirror& mirror, uint32_t width,
                                               uint32_t height)
{
    if (width == 0 || height == 0)
        return false;
    if (mirror.ColorTexture.IsValid() && width == mirror.Width && height == mirror.Height)
        return true;

    if (mirror.ColorTexture.IsValid())
        device.DestroyTexture(mirror.ColorTexture);
    mirror.ColorTexture = {};

    TextureDesc td{};
    td.width = width;
    td.height = height;
    td.depth = 1;
    td.mipLevels = 1;
    td.arrayLayers = 1;
    td.sampleCount = 1;
    td.format = static_cast<uint32_t>(kReflectionColorFormat);
    td.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
    // Rests in ShaderResource so the surface's descriptor-direct sample sees a
    // stable layout and next frame's import starts from a defined state.
    td.initialState = ResourceState::ShaderResource;
    td.debugName = mirror.Name.c_str();
    mirror.ColorTexture = device.CreateTexture(td);
    if (!mirror.ColorTexture.IsValid())
        return false;
    mirror.Width = width;
    mirror.Height = height;

    if (!m_Sampler.IsValid())
        m_Sampler =
            device.CreateSampler(SamplerDesc::MaterialLinearClamp("Ocean_PlanarReflection_Sampler"));
    return m_Sampler.IsValid();
}

Mathematics::Vector3 OceanPlanarReflection::DrawPlane(const CameraData& main, const OceanParamsGPU& params,
                                                       const OceanClipSim& clip, const OceanAnchor& anchor,
                                                       uint32 width, uint32 height, bool letterboxed)
{
    using Mathematics::Vector3;
    // The surface samples in full-target UVs. An inset source viewport does not project
    // the same ray as the full-size mirror at that UV.
    if (letterboxed)
        return {};

    Vector4 bounds;
    // The FFT vertex path clamps each displacement component. A dynamic horizontal slope has no such
    // bound. A camera inside the wave band, or a different sector's clip grid, keeps the full mirror.
    if (params.DefaultClippingState != 1.0f || params.FFTCascadeCount == 0u ||
        params.DynWavesHorizontalDisplacement != 0.0f || params.MaxHorizontalDisplacement < 0.0f ||
        params.MaxVerticalDisplacement < 0.0f || params.DynWavesDisplacementClamp < 0.0f ||
        main.proj[3][3] != 0.0f || width < 32u || height < 32u ||
        OceanCameraSector(main) != anchor || !clip.TryGetSampledRectangle(bounds))
        return {};

    const float heightAbove = static_cast<float>(Engine::Renderer::CameraEye(main).Y - params.SeaLevel);
    // The vertex shader adds both offsets to the absolute fp32 sea level before rebasing.
    // Include rounding of both additions even when one ulp is larger than the wave itself.
    const float amplitude = params.MaxVerticalDisplacement + params.DynWavesDisplacementClamp;
    const float wave = amplitude + 4.0f * std::numeric_limits<float>::epsilon() *
                                       (std::abs(params.SeaLevel) + amplitude);
    if (!(heightAbove > wave))
        return {};

    // The mirror reflects Y before the main projection. Its oblique near plane changes only clip Z.
    // Invert the three direction rows (clip X, Y and W) to express a ray as center + x*right + y*up.
    const auto row = [&](int i)
    {
        return Vector3(main.viewProjRel[0][i], -main.viewProjRel[1][i], main.viewProjRel[2][i]);
    };
    const Vector3 x = row(0), y = row(1), w = row(3);
    const Vector3 xAxis = Vector3::Cross(y, w);
    const float det = Vector3::Dot(x, xAxis);
    if (!(std::abs(det) > 1e-6f))
        return {};
    const Vector3 right = xAxis / det;
    const Vector3 up = Vector3::Cross(w, x) / det;
    const Vector3 center = Vector3::Cross(x, y) / det;

    // Each side of the displaced rectangle bounds a cone from the mirror eye. At either sign of the
    // offset, use the wave height giving the smallest slope. Pick the plane with the largest corner violation.
    MirrorDrawPlanes planes{right, up, center, w, heightAbove, wave, params.MaxHorizontalDisplacement, width, height};
    const Vector3 eye = Engine::Renderer::CameraEyeRelativeToOrigin(main);
    planes.Consider({1, 0, 0}, bounds.x - eye.x);
    planes.Consider({-1, 0, 0}, eye.x - bounds.z);
    planes.Consider({0, 0, 1}, bounds.y - eye.z);
    planes.Consider({0, 0, -1}, eye.z - bounds.w);
    return planes.Best;
}

bool OceanPlanarReflection::DeclareForView(Engine::Renderer::Pipeline::ViewDeclare& d, const OceanParamsGPU& params,
                                           const OceanClipSim& clip, const OceanAnchor& anchor,
                                           float resolutionScale)
{
    const float seaLevel = params.SeaLevel;
    auto& rs = d.Services;
    auto* device = rs.GetDevice();
    if (!device)
        return false;
    m_Device = device;
    m_RenderServices = &rs;

    if (!m_ViewReleased)
        m_ViewReleased = rs.Views().RegisterViewReleased([this](ViewId viewId) { ReleaseView(viewId); });
    std::unique_ptr<Mirror>& slot = m_MirrorsByView.GetOrInsert(d.View.id);
    if (!slot)
    {
        slot = std::make_unique<Mirror>();
        slot->Name = "Ocean_PlanarReflection_View" + std::to_string(d.View.id);
        slot->DepthName = slot->Name + "_Depth";
    }
    Mirror& mirror = *slot;
    mirror.Ready = {};

    // A copy, not a reference: FindCameraData points into the view registry's camera list, and the first
    // frame's EnsureView adds a camera to it.
    const CameraId mainCameraId = d.View.cameraId;
    const CameraData* mainCamData = rs.Views().FindCameraData(mainCameraId);
    if (!mainCamData)
        return false;
    const CameraData mainCam = *mainCamData;
    // Uninitialized camera (e.g. a thumbnail before its first update): inverting a
    // zero projection produces NaNs that poison culling.
    if (!HasProjection(mainCam))
        return false;

    EnsureView(rs, mirror, d.View.id, d.View.renderLayerMask, d.View.worldId);
    if (mirror.ViewId == 0)
        return false;

    // OnDemand view: each declare requests extraction for this frame and the next.
    // After two frames with no declare the request lapses. The next declare then has
    // no submissions, so the bucketer declines and the surface shows the sky dome.
    rs.Views().RequestViewFrame(mirror.ViewId);

    const float scale = std::clamp(std::isfinite(resolutionScale) ? resolutionScale : 0.5f,
                                   0.125f, 1.0f);
    const uint32_t w = std::max(1u, static_cast<uint32_t>(
        std::ceil(static_cast<float>(d.RenderWidth) * scale)));
    const uint32_t h = std::max(1u, static_cast<uint32_t>(
        std::ceil(static_cast<float>(d.RenderHeight) * scale)));
    if (!EnsureColorTexture(*device, mirror, w, h))
        return false;

    // Publish the same camera the global mesh cull used for this frame's mirror.
    rs.Views().SetCameraData(mirror.CameraId, MakeMirroredCamera(mainCam, seaLevel),
                             rs.Views().FindCameraRanges(mainCameraId));
    const MaterialKeyword fog = PublishMirrorViewBuffers(d, mirror, seaLevel, w, h);

    // Track the main view's mask/world each frame (cheap; covers a main-view
    // reconfigure). These persist on the view for next frame's extraction.
    rs.Views().SetViewRenderLayerMask(mirror.ViewId, d.View.renderLayerMask);
    rs.Views().SetViewWorldId(mirror.ViewId, d.View.worldId);

    // Build the secondary view's draw stream, then schedule its bucketer twin —
    // the same ordering the editor thumbnail path uses (lights -> batch keys ->
    // bucketer, all before AddWorldPassForView). A bucketer refusal means the
    // GPU-driven spine isn't stamped on this frame incarnation: decline cleanly
    // (sky-dome fallback) rather than render a stale/blank reflection.
    rs.WriteViewLightBuffer(mirror.ViewId);
    rs.BuildWorldBatchKeysForView(mirror.ViewId);
    const bool letterboxed = rs.Views().GetViewLetterbox(d.View.id).active;
    const auto drawPlane = DrawPlane(mainCam, params, clip, anchor, w, h, letterboxed);
    if (!rs.ScheduleBucketerDispatchesForView(d.Frame, mirror.ViewId, drawPlane))
        return false;

    // Clear config on the ViewDesc — AddWorldPassForView reads it at declaration.
    // Transparent background (alpha 0 = no reflected geometry), reverse-Z far.
    Rendering::ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearColorValue = ColorLinear(0.0f, 0.0f, 0.0f, 0.0f);
    clear.clearDepth = true;
    clear.clearDepthValue = Rendering::ReverseZ::kClearFar;
    rs.Views().SetViewClearConfig(mirror.ViewId, clear);

    // Targets: the feature-owned colour (imported external, so the contributor can
    // bind it descriptor-direct on the surface draw) + a pooled depth (graph-
    // internal only; a transient would trip BuildPassResourcesRG's ge_sceneDepth
    // physical resolve, so use a persistent pool import like the thumbnail path).
    const RG::RGTexture color = d.Frame.ImportExternalTexture(
        mirror.Name.c_str(), mirror.ColorTexture, ResourceState::ShaderResource,
        kReflectionColorFormat);

    TextureDesc dd{};
    dd.width = w;
    dd.height = h;
    dd.depth = 1;
    dd.mipLevels = 1;
    dd.arrayLayers = 1;
    dd.sampleCount = 1;
    dd.format = static_cast<uint32_t>(rs.GetDepthFormat());
    dd.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
    dd.debugName = mirror.DepthName.c_str();
    const RG::RGTexture depth = d.Frame.ImportPersistentTexture(mirror.DepthName.c_str(), dd);
    if (!color.IsValid() || !depth.IsValid())
        return false;

    // Emit the registered forward producers for this view; the CBT terrain draws the declaring view's
    // tree of this frame. The meshes reflect through the bucketer stream above.
    rs.EmitProducerForwardCommandsForView(mirror.ViewId, Engine::Renderer::ForwardEmitPurpose::PlanarReflection);

    Engine::Renderer::RenderServices::WorldPassTargetsRG targets{};
    targets.Color = color;
    targets.Depth = depth;
    if (fog != MaterialKeyword::None)
        targets.SkyBackdrop = d.ResolveTexture(Engine::Renderer::Pipeline::Names::Res::SkyBackdrop);
    // The declaring view's world pass keywords: this frame's if its world pass has declared, else last frame's.
    // Pre-exposure reads as 1 (no render graph), so the mirror stores absolute radiance and the water surface
    // applies the main view's P.
    const std::optional<MaterialKeyword> recorded = rs.GetWorldPassKeywords(d.View.id);
    const MaterialKeyword declared =
        recorded ? *recorded : rs.Views().GetViewDeclaredWorldPassKeywords(d.View.id).value_or(MaterialKeyword::None);
    const auto world = rs.AddWorldPassForView(d.Frame, mirror.ViewId, targets,
                                              PlanarReflectionWorldPassKeywords(declared, fog));
    if (!world.Pass.IsValid())
        return false;

    // The same-frame consumer (OceanSurface) declares its Sampled read via
    // ImportForSampling + the sampledTextures span — a real RAW edge that both
    // orders the surface after this mirror pass and lands the
    // RenderTarget->ShaderReadOnly transition before it records. MarkOutput
    // sink-anchors the hidden reflection span (bucketer -> world pass) against
    // culling and restores ShaderReadOnly on frames where the surface declines.
    d.Frame.MarkOutput(color, RG::RGImageLayout::ShaderReadOnly);

    mirror.Ready.Frame = d.Frame.FrameIndex();
    return true;
}

RG::RGTexture OceanPlanarReflection::ImportForSampling(RG::RGFrame& frame, ViewId viewId) const
{
    const Mirror* mirror = Find(viewId);
    if (!mirror || !mirror->IsReady(frame.FrameIndex()))
        return {};
    return frame.ImportExternalTexture(mirror->Name.c_str(), mirror->ColorTexture, ResourceState::ShaderResource,
                                       kReflectionColorFormat);
}

} // namespace GameEngine::Ocean
