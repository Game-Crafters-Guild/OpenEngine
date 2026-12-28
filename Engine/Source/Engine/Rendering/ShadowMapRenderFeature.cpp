#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/CameraUtils.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/DirectionalShadowProjectSettings.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewLodPolicy.h"

#include "Logger/Logger.h"
#include "Rendering/Camera/CameraDerivation.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Core/BindlessResourceManager.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RendererProfile.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SunGlareConstants.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <string>

#include <glm/gtc/matrix_access.hpp>

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;

using Mathematics::AABB;
using Mathematics::Matrix4x4;
using Mathematics::Vector2;
using Mathematics::Vector3;
using Mathematics::Vector3Int;
using Mathematics::Vector4;

// Pull light position back by this factor (in units of bounding radius)
// so that shadow casters between the light and the cascade sphere are
// not clipped by the near plane.
static constexpr float kShadowFrustumExtension = 1.5f;

// Each cascade extends its depth slice by this fraction past both ends so
// adjacent cascades overlap (both hold valid shadow data in the read-side blend
// zone). Cascade 0 keeps the same overlap ahead of its start that the last
// cascade keeps past the measured far bound.
static constexpr float kCascadeOverlapFraction = 0.2f;

// The receivers' cascade blend band as a fraction of the cascade's own depth
// range, mirrored from kCascadeBlendFraction in shadow_cascade_blend.glsl: a
// fragment this close before a split also samples the next cascade, so that
// cascade must hold it: the next cascade's slice starts no later than the band
// (ComputeCascades), also where the band is longer than the slice overlap. No
// world-unit floor: a band longer than the cascade makes the finer cascade
// never win.
static constexpr float kCascadeBlendFraction = 0.175f;

// How far a shadow lookup reaches around its receiver, in texels of the
// cascade, beyond the penumbra ceiling ReceiverMarginWorld already holds in
// world units: the blocker search's widest disk, 64 taps
// (kPcssSearchTexelsPerRootTap * sqrt(64) = 32 texels in shadow_sampling.glsl),
// plus the min/max pyramid query's 1.5-texel margin and a texel of rounding.
// The search is bounded by the kernel cap too, so this is an upper bound.
// A box fitted to measured receivers holds this much around them.
static constexpr float kReceiverFilterReachTexels = 35.0f;
// World units around a measured receiver on top of the project's normal offset
// and penumbra ceiling: a receiver that moved in the few frames the readback
// takes (a walking unit covers centimetres) and the gap between the reduce's
// one-in-four samples.
static constexpr float kReceiverMotionAllowanceWorld = 0.5f;
// The sun glare reads every cascade along the eye's column, out to the side by SunGlareColumnReachWorld (3.3 m). The
// bound rounds it up.
static constexpr float kSunGlareColumnReachWorld = 4.0f;
static_assert(kSunGlareColumnReachWorld >= SunGlareColumnReachWorld(kSunAngularRadiusRad),
              "the sun glare reads past the column that each cascade's caster outline holds");
// A cascade narrower than this half extent (world units) keeps its side planes: its NDC is not usable.
static constexpr float kMinCullHalfExtent = 1.0e-4f;
// SDSM depth steps (SdsmDepthStep at the range end) that a view with one air-only cascade needs its nearest surface
// inside the range end before it fits four again, when the fade band is narrower. A wobble of one step cannot cross it.
static constexpr float kAirOnlyReturnSteps = 2.0f;

// ── Cascade ortho-extent snap (rotation stability) ──
// Cascade 0 uses tighter guard/snap bands to spend more of its fixed-size
// map on nearby receivers. Far cascades retain the wider stability budget.
// One lookup feeds both the refit and frozen-fit reuse paths so their coverage
// and shrink decisions cannot drift apart.
struct CascadeFitTuning
{
    float ExtentSnapBandFraction;
    float FreezeGuardBandFraction;
};

constexpr CascadeFitTuning GetCascadeFitTuning(uint32_t cascadeIndex)
{
    return cascadeIndex == 0
        ? CascadeFitTuning{1.0f / 16.0f, 1.0f / 16.0f}
        : CascadeFitTuning{1.0f / 8.0f, 1.0f / 8.0f};
}
// Shrink deadband: a raw half-extent up to this factor below the previously
// snapped value reuses the previous bucket, so SDSM's slow contraction can't
// oscillate across a band edge frame after frame.
static constexpr float kExtentShrinkHysteresis = 0.85f;

// ── Fit-freeze budgets (GE_SHADOW_FIT_FREEZE) ──
// Guard band applied on every refit: the raw light-space half-extent (and the
// far depth bound) are inflated by this fraction before snapping, so the
// frozen ortho box has at least this much slice travel budget per side before
// the coverage test forces a refit. Costs the same fraction in worldPerTexel
// (measured A/B against the per-frame refit baseline); buys tens of frames of
// byte-stable fit under typical orbit/fly speeds.
// Footprint drift band, in light NDC (a fraction of the half extent). The cull
// adds this slack to the frozen caster footprint. A frozen fit refits when a
// fresh side or a frozen side lies more than this band past the other.
static constexpr float kFreezeFootprintDriftFraction = 0.10f;
// LOD drift bound: refit when the camera has travelled further than this
// fraction of the cascade's far slice distance (floored for near cascades)
// from the frozen LOD camera. Bounds the silhouette-LOD staleness of retained
// layers to a distance error that shadow LOD selection cannot resolve anyway.
static constexpr float kFreezeLodDriftFraction = 0.05f;
static constexpr float kFreezeLodDriftMinWorld = 2.0f;

namespace
{

// GE_SHADOW_CASTER_REDUCTION=0 forces the shadow caster culling planes back to
// the untightened baseline (the A/B lane and kill switch). Any other value (or
// unset) keeps the caster footprint tightening. Read once at process start
// so the branch is stable for the process lifetime; the baseline lane stays
// in-tree, deleted only after the flip soaks.
bool IsCasterReductionEnabled()
{
    static const bool s_Enabled = []()
    {
        const char* env = std::getenv("GE_SHADOW_CASTER_REDUCTION");
        return !env || std::strcmp(env, "0") != 0;
    }();
    return s_Enabled;
}

// The step (world units) of the grid that a stabilized SDSM depth near `depth` lies on: a power of two that keeps ten
// fractional bits within each distance octave (0.125 m from 128 m to 256 m).
float SdsmDepthStep(float depth)
{
    return std::ldexp(1.0f, std::ilogb(depth) - 10);
}

// Extract the 8 corners of a frustum defined by the inverse view-projection matrix.
// NDC corners in LH [1,0] reverse-Z depth: z=1 near, z=0 far.
void ExtractFrustumCornersWS(const Matrix4x4& invViewProj, Vector3 outCorners[8])
{
    const Vector4 ndcCorners[8] = {
        {-1, -1, 1, 1}, { 1, -1, 1, 1}, { 1,  1, 1, 1}, {-1,  1, 1, 1}, // near (reverse-Z: z=1)
        {-1, -1, 0, 1}, { 1, -1, 0, 1}, { 1,  1, 0, 1}, {-1,  1, 0, 1}, // far  (reverse-Z: z=0)
    };

    for (int i = 0; i < 8; ++i)
    {
        Vector4 ws = invViewProj.Transform(ndcCorners[i]);
        float invW = 1.0f / ws.w;
        outCorners[i] = Vector3{ws.x * invW, ws.y * invW, ws.z * invW};
    }
}

// Light view matrix from a rotation-only look-at plus an eye position, with the
// translation column accumulated in double and rounded to fp32 once on store.
// Never MakeLookAtLH(eye, eye + ld) for this: that reconstructs the forward
// vector as fl(eye + ld) − eye, quantizing the light DIRECTION at ULP(|eye|)
// (~0.2° of shadow-camera rotation wobble at |eye| 5e4, garbage at Earth
// radius). The rotation comes in already built from the light direction alone,
// so it never touches |eye|.
Matrix4x4 MakeLightViewAtEye(const Matrix4x4& rotOnly, double eyeX, double eyeY, double eyeZ)
{
    Matrix4x4 view = rotOnly;
    float* v = view.Data();
    v[12] = static_cast<float>(-(static_cast<double>(v[0]) * eyeX +
                                 static_cast<double>(v[4]) * eyeY +
                                 static_cast<double>(v[8]) * eyeZ));
    v[13] = static_cast<float>(-(static_cast<double>(v[1]) * eyeX +
                                 static_cast<double>(v[5]) * eyeY +
                                 static_cast<double>(v[9]) * eyeZ));
    v[14] = static_cast<float>(-(static_cast<double>(v[2]) * eyeX +
                                 static_cast<double>(v[6]) * eyeY +
                                 static_cast<double>(v[10]) * eyeZ));
    return view;
}

// The light-space x and y of a world-frame point under a rotation-only light matrix, in double.
void LightSpaceXY(const Matrix4x4& lightRot, const Mathematics::Vector3F64& p, double& x, double& y)
{
    x = lightRot[0][0] * p.X + lightRot[1][0] * p.Y + lightRot[2][0] * p.Z;
    y = lightRot[0][1] * p.X + lightRot[1][1] * p.Y + lightRot[2][1] * p.Z;
}

// A point of the texel grid (ShadowMapRenderFeature::TexelGridAnchor: light-space x and y equal to the phase modulo
// the texel) within half a texel of the eye, render-origin-relative, in double: an fp32 rounding of it would move the
// grid by a fraction of a texel from frame to frame.
Mathematics::Vector3F64 TexelGridPointNearEye(const Matrix4x4& lightRot, double phaseX, double phaseY,
                                              const Mathematics::Vector3F64& eye,
                                              const Mathematics::Vector3F64& origin, double texelWorldSize)
{
    double eyeX = 0.0;
    double eyeY = 0.0;
    LightSpaceXY(lightRot, eye, eyeX, eyeY);
    // The offsets nearest to zero: Wrap gives [0, texel), so it runs half a texel ahead.
    const double halfTexel = 0.5 * texelWorldSize;
    const double dx = Math::Wrap(phaseX - eyeX + halfTexel, texelWorldSize) - halfTexel;
    const double dy = Math::Wrap(phaseY - eyeY + halfTexel, texelWorldSize) - halfTexel;
    const Matrix4x4& r = lightRot;
    // The light's x and y axes in the world frame are the first two rows of the rotation.
    return Mathematics::Vector3F64(eye.X - origin.X + dx * r[0][0] + dy * r[0][1],
                                   eye.Y - origin.Y + dx * r[1][0] + dy * r[1][1],
                                   eye.Z - origin.Z + dx * r[2][0] + dy * r[2][1]);
}

// The shift of a light VP's clip translation that puts `gridPointRel`, a point of the texel grid relative to the
// VP's frame, on a texel edge. The VP's world-frame twin takes the same shift.
void ClipShiftToTexelGrid(const Matrix4x4& lightVP, uint32_t resolution, const Mathematics::Vector3F64& gridPointRel,
                          double& shiftX, double& shiftY)
{
    const double clipTexelSize = 2.0 / static_cast<double>(resolution);
    const float* d = lightVP.Data();
    const double x = d[0] * gridPointRel.X + d[4] * gridPointRel.Y + d[8] * gridPointRel.Z + d[12];
    const double y = d[1] * gridPointRel.X + d[5] * gridPointRel.Y + d[9] * gridPointRel.Z + d[13];
    shiftX = std::round(x / clipTexelSize) * clipTexelSize - x;
    shiftY = std::round(y / clipTexelSize) * clipTexelSize - y;
}

void ShiftClipTranslation(Matrix4x4& lightVP, double shiftX, double shiftY)
{
    float* d = lightVP.Data();
    d[12] = static_cast<float>(static_cast<double>(d[12]) + shiftX);
    d[13] = static_cast<float>(static_cast<double>(d[13]) + shiftY);
}

// Up vector of the cascade light basis: world up, or world forward when the
// light is within ~8 degrees of vertical (a look-at needs a non-parallel up).
Vector3 CascadeLightUp(const Vector3& lightDirection)
{
    const Vector3 up{0.0f, 1.0f, 0.0f};
    return std::abs(Vector3::Dot(lightDirection, up)) > 0.99f ? Vector3{0.0f, 0.0f, 1.0f} : up;
}

// Light-NDC XY rectangle (xMin, yMin, xMax, yMax) in (x, y, z, w) of a light-space box under
// a cascade fit centred at (centerXLS, centerYLS) with `halfExtent`: exact up
// to the half-texel clip-translation snap the fit applies afterwards.
Vector4 LightSpaceBoxToNdc(const AABB& box, float centerXLS, float centerYLS, float halfExtent)
{
    const float invHalf = 1.0f / std::max(halfExtent, 1e-6f);
    return Vector4{(box.min.x - centerXLS) * invHalf, (box.min.y - centerYLS) * invHalf,
                   (box.max.x - centerXLS) * invHalf, (box.max.y - centerYLS) * invHalf};
}

// The light-NDC XY of `point` through the orthographic `lightVP`.
Vector2 LightNdcXY(const Matrix4x4& lightVP, const Vector3& point)
{
    const Vector4 clip = lightVP.Transform(Vector4{point.x, point.y, point.z, 1.0f});
    return Vector2{clip.x / clip.w, clip.y / clip.w};
}

} // namespace

namespace
{
Rendering::BufferDesc SdsmSlotDesc()
{
    // Storage: the depth-reduce dispatch writes the slot directly. The memory
    // class is Readback because the CPU maps and copies the slot out once per
    // view per frame; the class never constrained vkUsage — that is built from
    // BufferDesc::usage — so Storage and Readback compose on the native
    // backends. On WebGPU they cannot, and the ring splits the slot into a
    // written buffer plus a mappable one; that is invisible here (see
    // RGReadbackRing::Init and the reduce pass's ResolveSdsmSlotRG).
    Rendering::BufferDesc bd{};
    bd.size = ShadowReceiverMeasurement::kResultBytes;
    bd.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage)
             | static_cast<uint32_t>(Rendering::BufferUsage::TransferDst);
    bd.memoryUsage = Rendering::BufferMemoryUsage::Readback;
    bd.flags = Rendering::BufferCreateFlags::PersistentlyMapped;
    return bd;
}
} // namespace

ShadowMapRenderFeature::ShadowMapRenderFeature()
    : m_SdsmRingRG(SdsmSlotDesc(), "SDSM_DepthBounds.RenderGraph.View")
{
    // Motion round-robin: the built-in default (cap 2 / maxAge 2, the measured
    // lane from the 2026-07 design gates) applies unless the environment
    // overrides it (runtime setters can still override; the env is the
    // launch-time A/B lane and kill switch). Cap 0 = off.
    if (const char* cap = std::getenv("GE_SHADOW_MOTION_CAP"))
        m_MotionCap = static_cast<uint32_t>(std::strtoul(cap, nullptr, 10));
    if (const char* age = std::getenv("GE_SHADOW_MOTION_MAX_AGE"))
        SetMotionMaxAge(static_cast<uint32_t>(std::strtoul(age, nullptr, 10)));
    // Fit freeze: default ON; GE_SHADOW_FIT_FREEZE=0 forces the per-frame
    // refit baseline (the A/B lane and kill switch).
    if (const char* freeze = std::getenv("GE_SHADOW_FIT_FREEZE"))
        m_FitFreezeEnabled = std::strcmp(freeze, "0") != 0;
    if (const char* outlineCull = std::getenv("GE_SHADOW_OUTLINE_CULL"))
        m_CasterOutlineCullEnabled = std::strcmp(outlineCull, "0") != 0;
    if (const char* staticLayer = std::getenv("GE_SHADOW_STATIC_LAYER"))
        m_KeepStaticCasterLayers = std::strcmp(staticLayer, "0") != 0;
}

ShadowMapRenderFeature::~ShadowMapRenderFeature()
{
    // No release may reach ReleaseView while the textures below are destroyed.
    m_ViewReleased.Reset();
    if (m_Device)
    {
        if (m_ShadowSampler.IsValid())
            m_Device->DestroySampler(m_ShadowSampler);
        if (m_MsmSampler.IsValid())
            m_Device->DestroySampler(m_MsmSampler);
        if (m_MsmMomentsStub.IsValid())
            m_Device->DestroyTexture(m_MsmMomentsStub);
        m_SdsmRingRG.Destroy(m_Device);
        DestroyStaticLayerVerifyRings(m_Device);
        for (auto& [viewId, adopted] : m_ShadowMapByView)
        {
            // Pool-owned physicals (RenderGraph adopt) are destroyed by the pool.
            if (adopted.Physical.IsValid() &&
                m_PoolOwnedShadowMapViews.find(viewId) == m_PoolOwnedShadowMapViews.end())
                m_Device->DestroyTexture(adopted.Physical);
        }
    }
}

bool ShadowMapRenderFeature::Initialize(Rendering::IDevice* device, const CascadedShadowConfig& config)
{
    if (m_Initialized)
        return true;

    m_Device = device;
    m_Config = config;
    m_Config.NumCascades = std::min(config.NumCascades, kMaxShadowCascades);
    // A kept layer needs the layer copy; the class ranges exist only on the GPU-driven path.
    const auto& caps = device->GetCapabilities();
    m_DeviceKeepsStaticCasterLayers =
        caps.supportsTextureLayerCopy && Rendering::RendererProfile::FromCapabilities(caps).UseGpuDrivenDraws;

    // Create depth comparison sampler for hardware PCF (shared across views).
    m_ShadowSampler = device->CreateSampler(Rendering::SamplerDesc::ShadowComparePCF("ShadowCascadePCF"));

    m_Initialized = m_ShadowSampler.IsValid();
    return m_Initialized;
}

void ShadowMapRenderFeature::SetResolution(uint32_t resolution)
{
    resolution = std::max(1u, resolution);
    if (m_Config.Resolution == resolution)
        return;

    m_Config.Resolution = resolution;
    // Frozen fits carry the resolution used for their texel snap. The reuse
    // gate would reject them individually, but clearing both fit histories
    // makes the resolution transition atomic for all views and cascades.
    m_FrozenFits.clear();
    m_PrevSnappedHalfExtent.clear();
}

void ShadowMapRenderFeature::ApplyProjectSettings(const Rendering::DirectionalShadowProjectSettings& settings)
{
    m_ResolutionSource = settings.SizeSource();
    SetResolution(Rendering::DirectionalShadowProjectSettings::NearestResolutionStep(settings.EffectiveResolution()));
    SetShadowProjection(settings.StableProjection ? ShadowProjection::Stable : ShadowProjection::Close);
}

void ShadowMapRenderFeature::OnDeviceRebuilt(Rendering::IDevice* device)
{
    if (!device)
        return;
    m_Device = device;

    // The rebuild teardown freed every shadow GPU resource, but the cached handles
    // still read IsValid(). Drop the per-view resources WITHOUT destroying them
    // (pool-owned shadow maps are RG-freed; the rest are already dead) so the next
    // Declare re-allocates them, and drop the stale bindless refs (the bindless set
    // was recreated by slice 3a). None of these clears touches the device.
    m_ShadowMapByView.clear();
    m_SkippedCullCascadeMaskByView.Clear();
    m_RequireCullNextFrame = false;
    m_PoolOwnedShadowMapViews.clear();
    m_MsmMomentsByView.clear();
    m_CachedFrameData.clear();
    // The RG SDSM readback ring's slots are persistently-mapped buffers the
    // rebuild freed; their cached mapped pointers dangle (same UAF class as the
    // exposure readback rings). Drop the rings so AcquireSdsmSlotRG lazily
    // re-creates + re-maps them; buffer destroys inside are generational
    // no-ops on the dead handles.
    m_SdsmRingRG.Destroy(device);
    DestroyStaticLayerVerifyRings(device);
    m_PcssBindlessByView.clear();
    // Same for the pyramid's slots — the indices name descriptors in a bindless
    // set that no longer exists, and the pooled physical they viewed died with
    // the device. The pyramid's own device state (pipeline, reflected layout,
    // sampler) is dropped alongside, or its one-shot load would never rebuild
    // them.
    m_PyramidBindlessByView.clear();
    // The clouds' maps too: a slot of the old bindless set must not serve a new map that has the old handle.
    m_CloudShadows.clear();
    m_MinMaxPyramid.OnDeviceRebuilt();
    m_CascadeShadowCache.Reset();
    // Retained cascade layers died with the device; the motion round-robin
    // must not defer against (or upload fits for) content that no longer
    // exists.
    m_CascadeContentFit.clear();
    m_TintContentFit.clear();
    m_MotionPlanByView.clear();
    m_MotionScheduler.Reset();
    // Frozen fits are inputs, not content — but a device rebuild is a hard
    // reset everywhere else, and one refit per cascade is the cheapest way to
    // guarantee no pre-rebuild snapshot survives.
    m_FrozenFits.clear();

    // Lazily-created singletons (their getters recreate on !IsValid).
    m_MsmSampler     = {};
    m_MsmMomentsStub = {};

    // The comparison sampler is created eagerly in Initialize (its getter is not
    // lazy), so recreate it now over the dead handle.
    m_ShadowSampler = device->CreateSampler(Rendering::SamplerDesc::ShadowComparePCF("ShadowCascadePCF"));
}

Rendering::BufferHandle ShadowMapRenderFeature::AcquireSdsmSlotRG(
    const Rendering::RenderGraph::RGFrame& frame, Rendering::ViewId viewId,
    const ShadowReceiverMeasurement::Context& context)
{
    return m_SdsmRingRG.BeginWrite(m_Device, frame, viewId, context);
}

void ShadowMapRenderFeature::ResolveSdsmSlotRG(Rendering::ViewId viewId,
                                               Rendering::CommandList* cl,
                                               Rendering::BufferHandle slot)
{
    m_SdsmRingRG.RecordResolve(viewId, cl, slot);
}

void ShadowMapRenderFeature::OnFrameSubmittedRG(Rendering::RenderGraph::RGFrame& frame,
                                                     const Rendering::IDevice::GpuSyncToken& token)
{
    m_SdsmRingRG.OnFrameSubmitted(frame, token);
    for (const auto& rings : m_StaticLayerVerifyRings)
        if (rings)
            rings->OnFrameSubmitted(frame, token);
}

void ShadowMapRenderFeature::OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame)
{
    m_SdsmRingRG.OnFrameStreamRetired(frame);
    for (const auto& rings : m_StaticLayerVerifyRings)
        if (rings)
            rings->OnFrameStreamRetired(frame);
}

void ShadowMapRenderFeature::SetVerifyStaticCasterLayersForTests(bool enabled)
{
    m_VerifyStaticCasterLayers = enabled;
    // Off frees the readback slots.
    if (!enabled)
        DestroyStaticLayerVerifyRings(m_Device);
}

void ShadowMapRenderFeature::DestroyStaticLayerVerifyRings(Rendering::IDevice* device)
{
    for (auto& rings : m_StaticLayerVerifyRings)
    {
        if (rings)
            rings->Destroy(device);
        rings.reset();
    }
}

bool ShadowMapRenderFeature::TryResolveSdsmRG(Rendering::ViewId viewId, ShadowReceiverReadback& out)
{
    static_assert(offsetof(ShadowReceiverReadback, MaxWords) ==
                      ShadowReceiverMeasurement::kWordsPerSide * sizeof(uint32_t),
                  "the two result sides are read back as one contiguous block");
    return m_SdsmRingRG.ReadNewestInto(m_Device, viewId, out.MinWords,
                                       ShadowReceiverMeasurement::kResultBytes, &out.Measured);
}

const ShadowMapRenderFeature::SDSMBounds& ShadowMapRenderFeature::GetSDSMBounds(Rendering::ViewId viewId) const
{
    static const SDSMBounds kInvalidBounds{};
    auto it = m_SDSMBoundsByView.find(viewId);
    return it != m_SDSMBoundsByView.end() ? it->second : kInvalidBounds;
}

ShadowMapRenderFeature::SDSMBounds ShadowMapRenderFeature::ResolveSDSMBounds(
    float minNdc, float maxNdc, const ProjectionDepthTerms& depthTerms, float nearPlane, float farPlane,
    bool stabilize)
{
    if (!std::isfinite(minNdc) || !std::isfinite(maxNdc) ||
        !std::isfinite(nearPlane) || !std::isfinite(farPlane) ||
        minNdc < 0.0f || maxNdc > 1.0f || maxNdc <= minNdc ||
        nearPlane <= 0.0f || farPlane <= nearPlane)
        return {};

    SDSMBounds bounds;
    bounds.nearDepth = LinearizeReverseZDepthLH_ZO(maxNdc, depthTerms);
    bounds.farDepth = LinearizeReverseZDepthLH_ZO(minNdc, depthTerms);
    if (stabilize)
    {
        // A fixed NDC quantum is unbounded in perspective distance: rounding
        // a far sample below 1/1024 to zero expands a nearby fit to the camera
        // far plane. Quantize linear distance instead. Power-of-two steps
        // preserve ten fractional bits within each distance octave, bounding
        // the padding to 1/1024 of that distance without temporal convergence.
        const float nearQuantum = SdsmDepthStep(bounds.nearDepth);
        const float farQuantum = SdsmDepthStep(bounds.farDepth);
        bounds.nearDepth = std::max(nearPlane, std::floor(bounds.nearDepth / nearQuantum) * nearQuantum);
        bounds.farDepth = std::min(farPlane, std::ceil(bounds.farDepth / farQuantum) * farQuantum);
    }
    bounds.valid = bounds.farDepth > bounds.nearDepth;
    return bounds;
}

Matrix4x4 ShadowMapRenderFeature::CascadeLightRotation(const Vector3& lightDirection)
{
    return Mathematics::MakeLookAtLH(Vector3{0.0f, 0.0f, 0.0f}, lightDirection,
                                     CascadeLightUp(lightDirection));
}

const ShadowReceiverMeasurement& ShadowMapRenderFeature::GetShadowReceivers(Rendering::ViewId viewId) const
{
    static const ShadowReceiverMeasurement kNone{};
    const auto it = m_ShadowReceiversByView.find(viewId);
    return it != m_ShadowReceiversByView.end() ? it->second : kNone;
}

void ShadowMapRenderFeature::UpdateShadowReceivers(Rendering::ViewId viewId,
                                                   const ShadowReceiverMeasurement& measured)
{
    m_ShadowReceiversByView[viewId] = measured;
}

void ShadowMapRenderFeature::UpdateSDSMBounds(Rendering::ViewId viewId, float newNear, float newFar)
{
    // The readback is already asynchronous and conservatively quantized.
    // EMA contraction adds visible refitting after a camera move has stopped.
    // Adopt each valid result directly, independently of contact-shadow state.
    SDSMBounds& bounds = m_SDSMBoundsByView[viewId];
    bounds.nearDepth = newNear;
    bounds.farDepth = newFar;
    bounds.valid = true;
}

float ShadowMapRenderFeature::CascadeTexelSizeFrom(float cascade0Texel, float ratio,
                                                   uint32_t cascadeIndex)
{
    return std::max(cascade0Texel, 1e-6f) *
           std::pow(std::max(ratio, 1.0f), static_cast<float>(cascadeIndex));
}

float ShadowMapRenderFeature::CascadeTexelSize(const CascadedShadowConfig& config,
                                               uint32_t cascadeIndex)
{
    return CascadeTexelSizeFrom(config.Cascade0TexelSize, config.CascadeTexelRatio, cascadeIndex);
}

float ShadowMapRenderFeature::CascadeChainReach(const CascadedShadowConfig& config,
                                                float cascade0Texel, float nearPlane,
                                                float tanHalfY, float aspect, float maxFar)
{
    float sliceNear = nearPlane;
    for (uint32_t i = 0; i < config.NumCascades && i < kMaxShadowCascades; ++i)
    {
        const float texel = CascadeTexelSizeFrom(cascade0Texel, config.CascadeTexelRatio, i);
        const float halfExtent = 0.5f * static_cast<float>(config.Resolution) * texel;
        sliceNear = SolveSliceFarForRadius(sliceNear, halfExtent, tanHalfY, aspect, maxFar);
    }
    return sliceNear;
}

float ShadowMapRenderFeature::SolveCascade0TexelForDistance(const CascadedShadowConfig& config,
                                                            float nearPlane, float targetDistance,
                                                            float tanHalfY, float aspect)
{
    if (targetDistance <= nearPlane)
        return 1e-4f;

    // Closed form, not a search. Past a few metres a slice's bounding sphere is
    // dominated by its far ring — SliceBoundingSphereRadius takes the
    // f * sqrt(k2) branch — so the LAST cascade's reach is
    // halfExtent_last / sqrt(k2) almost independently of where it starts. Invert
    // that:
    //
    //   halfExtent_last = 0.5 * Resolution * texel0 * ratio^(N-1)
    //   reach           = halfExtent_last / sqrt(k2)
    //   =>  texel0      = 2 * reach * sqrt(k2) / (Resolution * ratio^(N-1))
    //
    // A bisection was tried first and is the wrong tool here: it needs a bracket
    // wide enough for every resolution/ratio/distance combination, and when the
    // bracket is wrong it does not fail — it silently returns an endpoint, which
    // reads as "AUTO produces absurdly tiny cascades" rather than as an error.
    const float k2 = tanHalfY * tanHalfY * (1.0f + aspect * aspect);
    const float lastRatio =
        std::pow(std::max(config.CascadeTexelRatio, 1.0f),
                 static_cast<float>(std::max<uint32_t>(config.NumCascades, 1u) - 1u));
    const float denom = static_cast<float>(std::max(config.Resolution, 1u)) * lastRatio;
    const float texel0 = 2.0f * targetDistance * std::sqrt(std::max(k2, 1e-8f)) / denom;
    return std::clamp(texel0, 1e-5f, 10.0f);
}

float ShadowMapRenderFeature::CascadeHalfExtentForTexel(const CascadedShadowConfig& config,
                                                        uint32_t cascadeIndex)
{
    return 0.5f * static_cast<float>(config.Resolution) * CascadeTexelSize(config, cascadeIndex);
}

float ShadowMapRenderFeature::WorldPerTexel(float orthoHalfExtent, uint32_t resolution)
{
    return resolution != 0u ? 2.0f * orthoHalfExtent / static_cast<float>(resolution) : 0.0f;
}

float ShadowMapRenderFeature::SliceBoundingSphereRadius(float nearDist, float farDist,
                                                        float tanHalfY, float aspect)
{
    // Corner offset factor: a slice corner at distance d sits at
    // (d*aspect*tanHalfY, d*tanHalfY, d), so its squared lateral offset is
    // d^2 * k2 with k2 = tanHalfY^2 * (1 + aspect^2).
    const float k2 = tanHalfY * tanHalfY * (1.0f + aspect * aspect);
    const float n = std::max(nearDist, 0.0f);
    const float f = std::max(farDist, n + 1e-4f);

    // Equidistant centre from the near and far corner rings sits at
    // c = (n+f)(k2+1)/2. When that lands beyond the far plane the far ring alone
    // bounds the slice, and the tightest sphere is centred ON the far plane.
    if (k2 >= (f - n) / (f + n))
        return f * std::sqrt(k2);

    const float c = 0.5f * (n + f) * (k2 + 1.0f);
    return std::sqrt(f * f * k2 + (f - c) * (f - c));
}

float ShadowMapRenderFeature::SolveSliceFarForRadius(float nearDist, float radius, float tanHalfY,
                                                     float aspect, float maxFar)
{
    if (radius <= 0.0f || maxFar <= nearDist)
        return std::max(maxFar, nearDist);

    // A slice that already exceeds the radius at maxFar simply reaches maxFar.
    if (SliceBoundingSphereRadius(nearDist, maxFar, tanHalfY, aspect) <= radius)
        return maxFar;

    float lo = nearDist;
    float hi = maxFar;
    // 40 halvings resolve any physically meaningful range to well under a
    // millimetre; the loop is bounded rather than tolerance-driven so it cannot
    // spin on a degenerate configuration.
    for (int i = 0; i < 40; ++i)
    {
        const float mid = 0.5f * (lo + hi);
        if (SliceBoundingSphereRadius(nearDist, mid, tanHalfY, aspect) <= radius)
            lo = mid;
        else
            hi = mid;
    }
    return lo;
}

void ShadowMapRenderFeature::ComputeSplits(float nearPlane, float farPlane, float tanHalfY,
                                                  float aspect, float worldTexelBase,
                                                  float outSplits[kMaxShadowCascades],
                                                  const SDSMBounds* sdsmBounds) const
{
    float effectiveNear = nearPlane;
    float effectiveFar = std::min(farPlane, m_Config.MaxShadowDistance);

    // WorldTexel derives the splits instead of authoring them: each cascade's
    // coverage is fixed by its authored texel size, so its reach is simply where
    // that box stops containing the frustum slice. SplitLambda has nothing to do
    // here, and SDSM must not participate — letting the measured depth bounds
    // move the splits would re-introduce exactly the per-frame drift an authored
    // texel size exists to remove.
    if (m_Config.Projection == ShadowProjection::WorldTexel)
    {
        float sliceNear = effectiveNear;
        for (uint32_t i = 0; i < m_Config.NumCascades && i < kMaxShadowCascades; ++i)
        {
            const float texel =
                CascadeTexelSizeFrom(worldTexelBase, m_Config.CascadeTexelRatio, i);
            const float halfExtent = 0.5f * static_cast<float>(m_Config.Resolution) * texel;
            const float far = SolveSliceFarForRadius(sliceNear, halfExtent, tanHalfY, aspect,
                                                     effectiveFar);
            // Strictly increasing even if a ladder rung cannot advance, so the
            // cascade select in the shader never sees a zero-width band.
            outSplits[i] = std::max(far, sliceNear + 1e-3f);
            sliceNear = outSplits[i];
        }
        return;
    }

    // Tighten range to SDSM-measured depth bounds if available.
    //
    // Close projection only. SDSM re-measures the visible depth range every
    // frame, so under Stable this is the single largest source of shimmer: the
    // splits chase the depth buffer, each slice resizes with them, and the ortho
    // extent — hence worldPerTexel — steps on almost every frame of camera
    // motion. Measured on a 4.8 m dolly: cascade 0's half-extent walked
    // 8 -> 7 -> 6 -> 5 -> 3 -> 22 -> 24, every step re-quantizing the whole map.
    // Stable pays for fixed splits with a looser fit; that is the trade.
    if (sdsmBounds && sdsmBounds->valid && m_Config.Projection == ShadowProjection::Close)
    {
        effectiveNear = std::max(nearPlane, sdsmBounds->nearDepth);
        effectiveFar = std::min(effectiveFar, sdsmBounds->farDepth);
        // Ensure valid range.
        if (effectiveFar <= effectiveNear)
            effectiveFar = effectiveNear + 1.0f;
    }

    const float lambda = m_Config.SplitLambda;
    const uint32_t n = m_Config.NumCascades;

    for (uint32_t i = 0; i < n; ++i)
    {
        float p = static_cast<float>(i + 1) / static_cast<float>(n);
        float logSplit = effectiveNear * std::pow(effectiveFar / effectiveNear, p);
        float uniformSplit = effectiveNear + (effectiveFar - effectiveNear) * p;
        outSplits[i] = lambda * logSplit + (1.0f - lambda) * uniformSplit;
    }
}

float ShadowMapRenderFeature::Cascade0SliceStart(const ShadowReceiverMeasurement* receivers,
                                                 float nearPlane, float split0,
                                                 const ShadowReceiverMeasurement::Context& current) const
{
    // Close only (UsableReceivers): the splits start at the measured near
    // bound there too.
    if (!UsableReceivers(receivers, current))
        return nearPlane;
    // The nearest receiver, pulled in by however far the camera has moved since
    // it was measured. The slice then extends ahead of it by the same overlap
    // fraction the last cascade keeps past the measured far bound.
    const float motion = ShadowReceiverMotionBound(*receivers, receivers->NearDepth, current);
    return std::clamp(receivers->NearDepth - motion, nearPlane, std::max(split0, nearPlane));
}

bool ShadowMapRenderFeature::NoSurfaceInShadowRange(const SDSMBounds* sdsmBounds, float farPlane,
                                                    bool heldAirOnly) const
{
    // Close only, as the SDSM split tightening: Stable and WorldTexel keep splits that do not follow the depth buffer.
    if (!sdsmBounds || !sdsmBounds->valid || m_Config.Projection != ShadowProjection::Close)
        return false;
    const float rangeEnd = std::min(farPlane, m_Config.MaxShadowDistance);
    if (sdsmBounds->nearDepth >= rangeEnd)
        return true;
    // Jitter and moving foliage make the measured depth wobble by SDSM steps. A surface inside the fade band is
    // partly faded, and the one cascade still holds it (NarrowFitToReceivers takes receivers up to the range end).
    const float fadeBand = std::max(m_Config.DistanceFadeFraction, 0.0f) * m_Config.MaxShadowDistance;
    const float returnMargin = std::max(fadeBand, kAirOnlyReturnSteps * SdsmDepthStep(rangeEnd));
    return heldAirOnly && sdsmBounds->nearDepth > rangeEnd - returnMargin;
}

CascadeFrameData ShadowMapRenderFeature::ComputeCascades(
    const Rendering::CameraData& camera, float nearPlane, float farPlane,
    const Vector3& lightDir, const SDSMBounds* sdsmBounds,
    Rendering::ViewId viewId, const SceneBoundsRel* sceneBounds,
    const ShadowReceiverMeasurement* receivers)
{
    CascadeFrameData result{};
    result.NumCascades = m_Config.NumCascades;
    result.DepthBias = m_Config.DepthBias;
    result.NormalBias = m_Config.NormalBias;
    result.MaxShadowDistance = m_Config.MaxShadowDistance;

    // Camera shape for the WorldTexel split solve, read out of the projection so
    // it cannot disagree with what the frustum corners below are extracted from:
    // proj[1][1] = 1/tan(fovY/2) and proj[0][0] = 1/(aspect*tan(fovY/2)).
    // Guarded because an orthographic or degenerate projection has no fovY; the
    // fallbacks only ever feed the WorldTexel branch, which such a camera does
    // not meaningfully use.
    const float projYY = camera.proj[1][1];
    const float projXX = camera.proj[0][0];
    const float tanHalfY = (std::abs(projYY) > 1e-6f) ? (1.0f / std::abs(projYY)) : 1.0f;
    const float aspect = (std::abs(projXX) > 1e-6f) ? std::abs(projYY / projXX) : 1.0f;

    // Resolve AUTO here, per CALL, not into a member: several views run this
    // each frame with very different far planes, so a feature-level cache is
    // whichever view ran last.
    const float worldTexelBase =
        (m_Config.Cascade0TexelSize > 0.0f)
            ? m_Config.Cascade0TexelSize
            : SolveCascade0TexelForDistance(m_Config, nearPlane,
                                            std::min(farPlane, m_Config.MaxShadowDistance),
                                            tanHalfY, aspect);

    // With no measured surface inside the shadow range, every surface takes the faded term. Only the air in
    // front of the camera and the eye read a cascade, so one cascade from the near plane to the range end serves.
    const CascadeFrameData* lastFrame = GetCachedFrameData(viewId);
    const bool airOnly = NoSurfaceInShadowRange(sdsmBounds, farPlane, lastFrame && lastFrame->AirOnly);
    result.AirOnly = airOnly;
    if (airOnly)
    {
        result.NumCascades = 1;
        result.SplitDistances[0] = std::min(farPlane, m_Config.MaxShadowDistance);
    }
    else
    {
        ComputeSplits(nearPlane, farPlane, tanHalfY, aspect, worldTexelBase, result.SplitDistances,
                      sdsmBounds);
    }

    // Camera-relative rendering: the whole cascade fit runs in the
    // render-origin-relative frame, against the same origin the world pass uses.
    //
    // Fitting in the relative frame is a precision requirement, not tidiness.
    // The frustum corners come out of an fp32 inverse view-projection, so at
    // world magnitude each one carries ~ULP(|eye|) — 0.8 m at Earth radius,
    // which is 20+ texels of cascade 0. Fitting to corners that wrong both
    // mis-centres the ortho box and sizes it against the wrong geometry, and
    // since the box is the slice's own AABB rounded up to a 12.5% band, a pose
    // near a band edge has no margin to absorb it: the true slice then falls
    // outside the emitted box and receivers in that band sample past the
    // cascade (CascadeFitWorldMagnitude.EmittedFitContainsTrueSliceAtPlanetary-
    // Magnitude). In the relative frame the corners, the light-space AABB, the
    // centre texel snap and the shadow-camera eye all stay at local magnitude,
    // where fp32 resolves a shadow texel with room to spare.
    //
    // In sector (0,0,0) viewProjRel is a bit copy of viewProj, so LightVPRel is a bit copy of LightVP.
    // LightVP stays world-space for the world-space caster culling in
    // OnScheduleCulling, which tolerates ULP(|eye|) (its slack is in meters).
    const Matrix4x4& cameraViewProjRel = camera.viewProjRel;
    result.RenderOriginSector = CameraRenderOriginSector(camera);

    // Inverse of the origin-relative camera VP, for extracting frustum corners.
    const Matrix4x4 invViewProjRel = Mathematics::Inverse(cameraViewProjRel);

    // Full frustum corners, render-origin-relative.
    Vector3 fullCornersRel[8];
    ExtractFrustumCornersWS(invViewProjRel, fullCornersRel);

    // For each cascade, interpolate near/far frustum slices and compute light VP.
    // fullCornersRel span [nearPlane, farPlane] in view-space depth, so the interpolation
    // factor must normalize against (farPlane - nearPlane), NOT (effectiveFar - nearPlane).
    //
    // Each cascade extends kCascadeOverlapFraction of its depth range past both
    // split boundaries (clamped to [0, 1]) so adjacent cascades overlap. This
    // ensures both cascades have valid shadow data at the blend zone,
    // eliminating the "double shadow" artifact from mismatched shadow shapes.
    const float frustumRange = farPlane - nearPlane;
    const bool freeze = m_FitFreezeEnabled;
    const Vector3 ldNorm = lightDir.Normalize();
    result.LightDirection = ldNorm;
    const Mathematics::WorldPosition eye = CameraEye(camera);
    ShadowReceiverMeasurement::Context currentCamera{};
    SetShadowReceiverCamera(camera, IsOrthographicProjectionLH_ZO(camera.proj), currentCamera);
    const float cascade0Start =
        airOnly ? nearPlane : Cascade0SliceStart(receivers, nearPlane, result.SplitDistances[0], currentCamera);
    // The receivers each cascade's box narrows to. A measurement taken under
    // another light direction or render origin (the sun moves, the readback
    // lands frames later) is carried into this frame's light space.
    const ShadowReceiverMeasurement* measured = UsableReceivers(receivers, currentCamera);
    const Matrix4x4 lightRot = CascadeLightRotation(ldNorm);
    Matrix4x4 measuredToCurrent;
    const Matrix4x4* measuredToCurrentPtr =
        measured && MeasuredToCurrentLightSpace(*measured, lightRot, result.RenderOriginSector,
                                                measuredToCurrent)
            ? &measuredToCurrent
            : nullptr;
    // The eye, render-origin-relative: the sun glare looks the cascades up there, and the GPU LOD
    // selection of a cascade slice reads it with the sector.
    const Vector3 eyeRel = CameraEyeRelativeToOrigin(camera);
    const TexelGridAnchor grid = AnchorTexelGrid(viewId, lightRot, eye, result.RenderOriginSector);
    // Each cascade's casters are culled to the outline of what its readers can sample, with caster reduction. A depth
    // that the motion deferral may hold also serves the readers of the next frames: the outline holds the camera
    // extrapolated by its last step. A deferral longer than the outline's poses keeps every caster.
    const uint32_t servedFrames = MotionServedFrames();
    const bool tracksOutline = IsCasterReductionEnabled() && m_CasterOutlineCullEnabled &&
                               servedFrames < CascadeCasterOutline::kMaxReaderPoses;
    const Matrix4x4 cameraStepRel = FindCameraStep(viewId);
    const CameraReaderFrustum readers =
        MakeCameraReaderFrustum(camera, invViewProjRel, FindEyeReaderSquare(viewId));
    for (uint32_t c = 0; c < result.NumCascades; ++c)
    {
        float cascadeNear = ((c == 0 ? cascade0Start : result.SplitDistances[c - 1]) - nearPlane) /
                            frustumRange;
        float cascadeFar = (result.SplitDistances[c] - nearPlane) / frustumRange;

        // Extend the frustum slice by the overlap fraction in both directions.
        float sliceRange = cascadeFar - cascadeNear;
        float overlap = sliceRange * kCascadeOverlapFraction;
        cascadeNear = std::max(0.0f, cascadeNear - overlap);
        cascadeFar = std::min(1.0f, cascadeFar + overlap);
        // Every lookup in the blend band before the split also reads this cascade, so the slice starts no later than
        // that band. The band can be longer than the overlap: cascade 0's band is a fraction of its depth from the eye.
        if (c > 0)
        {
            float readerNear = 0.0f;
            float readerFar = 0.0f;
            CascadeReaderDepthRange(result, c, readerNear, readerFar);
            cascadeNear = std::max(0.0f, std::min(cascadeNear, (readerNear - nearPlane) / frustumRange));
        }

        // Interpolate frustum corners for this cascade's slice.
        Vector3 cascadeCornersRel[8];
        for (int i = 0; i < 4; ++i)
        {
            Vector3 nearPt = fullCornersRel[i];
            Vector3 farPt = fullCornersRel[i + 4];
            Vector3 delta = farPt - nearPt;
            cascadeCornersRel[i] = nearPt + delta * cascadeNear;
            cascadeCornersRel[i + 4] = nearPt + delta * cascadeFar;
        }

        // What the box must hold: the slice, clamped to the scene, narrowed to
        // the receivers that can sample this cascade when SDSM measured them,
        // the visible surfaces and the visible air in front of them alike.
        // Cascade 0 keeps its slice, which starts at the nearest measured
        // surface, and adds the measured air in front of it: it is the
        // smallest box, so the few frames a camera move widens the lagging
        // measurement are a large share of it, and a box narrowed to them
        // changes its texel size as the camera moves.
        CascadeFitBounds bounds = SliceFitBounds(lightRot, cascadeCornersRel, sceneBounds);
        if (c == 0 && measured)
        {
            Vector3 fromNearCornersRel[8];
            for (int i = 0; i < 4; ++i)
            {
                fromNearCornersRel[i] = fullCornersRel[i];
                fromNearCornersRel[i + 4] = cascadeCornersRel[i + 4];
            }
            AABB fromNear = SliceFitBounds(lightRot, fromNearCornersRel, sceneBounds).Box;
            fromNear.Expand(lightRot.TransformPoint(eyeRel));
            HoldAirInFrontOfCascade0(*measured, cascade0Start, currentCamera, measuredToCurrentPtr,
                                     fromNear, bounds);
        }
        // The air-only cascade is also the last one: like every last cascade, it narrows to its receivers.
        const bool receiverFit =
            measured && (c > 0 || airOnly) &&
            NarrowFitToReceivers(*measured, result, c, currentCamera, measuredToCurrentPtr, bounds);
        if (!receiverFit)
        {
            // A box that keeps its slice serves receivers up to its edges, and
            // their lookups read past them: its casters are culled to the slice
            // box widened by that reach, sized in texels of the extent the
            // projection fits (the slice's sphere under Stable, the authored
            // extent under WorldTexel).
            const float fitHalfExtent =
                m_Config.Projection == ShadowProjection::Stable ? bounds.SphereRadius
                : m_Config.Projection == ShadowProjection::WorldTexel
                    ? 0.5f * static_cast<float>(m_Config.Resolution) *
                          CascadeTexelSizeFrom(worldTexelBase, m_Config.CascadeTexelRatio, c)
                    : std::max(bounds.Box.max.x - bounds.Box.min.x,
                               bounds.Box.max.y - bounds.Box.min.y) * 0.5f;
            const float reach = ReceiverReachWorld(fitHalfExtent);
            bounds.CasterBox = bounds.Box;
            bounds.CasterBox.Inflate(Vector3{reach, reach, 0.0f});
        }
        // The casters are culled to what the box was fitted to hold. Cascade 0
        // keeps its full box: a false cull there is the most visible.
        const bool footprintApplies = IsCasterReductionEnabled() && c > 0;

        // Fit freeze: while the frozen record still covers this frame's bounds
        // (coverage box, footprint drift, LOD drift — see FrozenCascadeFit),
        // re-emit it byte-for-byte together with its frozen cull-content
        // inputs, so every downstream consumer (cull planes, LOD selection,
        // static-cache key) sees inputs that only step on an actual refit.
        FrozenCascadeFit* frozen = nullptr;
        if (freeze)
            frozen = &m_FrozenFits[viewId][c];

        const float sliceFarDist = result.SplitDistances[c];
        CascadeFit fit;
        // A frozen fit serves any number of frames, which no camera extrapolation bounds: only a record with every
        // caster is reused. One step of the sun makes such a record. A sun that turns in successive frames makes records
        // with an outline, and the cascade refits once when that sun stops.
        const bool sunMoved = frozen && frozen->Valid &&
                              std::memcmp(&frozen->LightDir, &ldNorm, 3 * sizeof(float)) != 0;
        const bool sunKeepsTurning = sunMoved && frozen->SunTurned;
        if (frozen)
            frozen->SunTurned = sunMoved;
        if (frozen && frozen->Valid && frozen->Outline.EdgeCount == 0 &&
            CanReuseFrozenCascadeFit(*frozen, bounds, ldNorm, eye, c, m_Config.Resolution,
                                     result.RenderOriginSector, footprintApplies,
                                     m_Config.Projection))
        {
            fit = frozen->Fit;
        }
        else
        {
            const CascadeFitTuning tuning = GetCascadeFitTuning(c);
            fit = ComputeCascadeLightVP(bounds, lightDir, m_Config.Resolution, viewId, c,
                                        result.RenderOriginSector, worldTexelBase,
                                        freeze ? tuning.FreezeGuardBandFraction : 0.0f, grid);
            if (frozen)
            {
                frozen->Fit = fit;
                frozen->LightDir = ldNorm;
                frozen->CameraPos = eye;
                frozen->CullCameraViewProj = camera.viewProjRel;
                frozen->LodCameraPos = eyeRel;
                frozen->LodProjection = ViewLodPolicy::Projection(camera);
                frozen->SliceFarDist = sliceFarDist;
                frozen->Sector = result.RenderOriginSector;
                frozen->Resolution = m_Config.Resolution;
                // Capture-time footprint through the new fit: the rectangle the
                // cull tightens to while this record is reused.
                frozen->Footprint = LightSpaceBoxToNdc(bounds.CasterBox, fit.CenterXLS, fit.CenterYLS,
                                                       fit.OrthoHalfExtent);
                // The next frame may reuse the record unless the sun keeps turning: it keeps every caster.
                frozen->Outline = tracksOutline && sunKeepsTurning
                                      ? BuildCasterOutline(readers, cameraStepRel, servedFrames, result, c, fit,
                                                           footprintApplies ? &frozen->Footprint : nullptr)
                                      : CascadeCasterOutline{};
                frozen->Valid = true;
            }
        }
        result.LightVP[c] = fit.VP;
        result.LightVPRel[c] = fit.VPRel;
        result.OrthoHalfExtent[c] = fit.OrthoHalfExtent;
        result.DepthSpan[c] = fit.DepthSpan;

        // Cull-content snapshot: frozen inputs under the freeze, this frame's
        // live values otherwise (the cache key reads these either way).
        if (frozen)
        {
            result.CullCameraViewProj[c] = frozen->CullCameraViewProj;
            result.CasterFootprint[c] = frozen->Footprint;
            result.CasterOutline[c] = frozen->Outline;
            result.LodCameraPos[c] = frozen->LodCameraPos;
            result.LodOriginSector[c] = frozen->Sector;
            result.LodProjection[c] = frozen->LodProjection;
        }
        else
        {
            result.CullCameraViewProj[c] = camera.viewProjRel;
            result.CasterFootprint[c] =
                LightSpaceBoxToNdc(bounds.CasterBox, fit.CenterXLS, fit.CenterYLS, fit.OrthoHalfExtent);
            result.CasterOutline[c] =
                tracksOutline ? BuildCasterOutline(readers, cameraStepRel, servedFrames, result, c, fit,
                                                   footprintApplies ? &result.CasterFootprint[c] : nullptr)
                              : CascadeCasterOutline{};
            result.LodCameraPos[c] = eyeRel;
            result.LodOriginSector[c] = result.RenderOriginSector;
            result.LodProjection[c] = ViewLodPolicy::Projection(camera);
        }
        result.CasterFootprintApplies[c] = footprintApplies;
    }

    return result;
}

ShadowMapRenderFeature::TexelGridAnchor ShadowMapRenderFeature::AnchorTexelGrid(
    Rendering::ViewId viewId, const Matrix4x4& lightRot, const Mathematics::WorldPosition& eye,
    const Vector3Int& originSector)
{
    TexelGridPhase& phase = m_TexelGridPhaseByView.GetOrInsert(viewId);
    const Mathematics::Vector3F64 eyeWorld = eye.ExactOffsetFrom(Mathematics::WorldPosition{});
    // A turn of the light carries the phase by the eye's own light-space move, so the grid point at the eye stays
    // where it was on the light's axes: the grid turns about the eye. Bit-equal rotations carry nothing.
    if (phase.Valid && std::memcmp(phase.LightRot.Data(), lightRot.Data(), 16 * sizeof(float)) != 0)
    {
        double nowX = 0.0;
        double nowY = 0.0;
        double thenX = 0.0;
        double thenY = 0.0;
        LightSpaceXY(lightRot, eyeWorld, nowX, nowY);
        LightSpaceXY(phase.LightRot, eyeWorld, thenX, thenY);
        phase.PhaseX += nowX - thenX;
        phase.PhaseY += nowY - thenY;
    }
    phase.LightRot = lightRot;
    phase.Valid = true;

    TexelGridAnchor grid{};
    grid.LightRot = lightRot;
    grid.PhaseX = phase.PhaseX;
    grid.PhaseY = phase.PhaseY;
    grid.Eye = eyeWorld;
    grid.Origin = Mathematics::Vector3F64(static_cast<double>(originSector.x) * Mathematics::kWorldSectorSize,
                                          static_cast<double>(originSector.y) * Mathematics::kWorldSectorSize,
                                          static_cast<double>(originSector.z) * Mathematics::kWorldSectorSize);
    return grid;
}

bool ShadowMapRenderFeature::CanReuseFrozenCascadeFit(
    const FrozenCascadeFit& frozen, const CascadeFitBounds& fresh, const Vector3& lightDir, const Mathematics::WorldPosition& cameraPos, uint32_t cascadeIndex, uint32_t resolution,
    const Vector3Int& originSector, bool casterReduction, ShadowProjection projection)
{
    if (!frozen.Valid || frozen.Resolution != resolution)
        return false;
    // Exact matches: the frozen VP bakes the light rotation and the origin
    // rebase — either changing means the retained rasterization is for a
    // different projection, not a drifted one. The sector compare also keeps
    // the frame honest: the frozen fit's light-space internals below are
    // origin-relative, so they are only comparable against fresh bounds
    // rebased against the SAME origin.
    if (frozen.Sector != originSector)
        return false;
    if (std::memcmp(&frozen.LightDir, &lightDir, 3 * sizeof(float)) != 0)
        return false;

    // Receiver coverage: the fresh bounds must sit inside the frozen ortho box
    // and depth window — every fragment the CURRENT camera can select into this
    // cascade then projects inside the retained layer. Exact containment, no
    // allowance: the guard band added at refit IS the travel budget. Same
    // render-origin-relative light basis ComputeCascadeLightVP fitted in
    // (guaranteed by the sector compare above). The bounds are the ones
    // ComputeCascadeLightVP fits (clamped, narrowed to the measured receivers);
    // judged against anything else the frozen record would look stale every
    // frame and refit continuously.
    const Vector3 minLS = fresh.Box.min;
    const Vector3 maxLS = fresh.Box.max;
    const float he = frozen.Fit.OrthoHalfExtent;
    if (minLS.x < frozen.Fit.CenterXLS - he || maxLS.x > frozen.Fit.CenterXLS + he ||
        minLS.y < frozen.Fit.CenterYLS - he || maxLS.y > frozen.Fit.CenterYLS + he)
        return false;
    if (minLS.z < frozen.Fit.NearZLS || maxLS.z > frozen.Fit.FarZLS)
        return false;

    // Shrink refit: containment alone would let an SDSM-contracted slice
    // reuse the frozen box forever, pinning worldPerTexel at capture size.
    // Compute the snapped half-extent a fresh refit would produce (same
    // guard band, same bands) and refit once the frozen box is more than one
    // band oversize AND the raw extent sits below the refit hysteresis
    // deadband — the refit then provably lands at least one band smaller
    // (the hysteresis can't cancel it), and slow SDSM breathing inside a
    // band or the deadband can never oscillate.
    //
    // WorldTexel has no shrink refit to do: the extent is authored, so a refit
    // would land on exactly the value already frozen and the test can only ever
    // cost a pointless re-render. Skipping it is required, not an optimisation —
    // the fresh-extent arithmetic below reconstructs a FITTED extent, which this
    // mode never emits, so running it would compare the frozen box against a
    // quantity the fit never produced and refit every frame.
    if (projection != ShadowProjection::WorldTexel)
    {
        const CascadeFitTuning tuning = GetCascadeFitTuning(cascadeIndex);
        // MUST mirror ComputeCascadeLightVP's extent source for the SAME projection
        // mode, or the frozen box is measured against a quantity the fit never
        // emitted and the shrink refit fires every frame.
        const float freshRaw = projection == ShadowProjection::Stable
                                   ? fresh.SphereRadius
                                   : std::max(maxLS.x - minLS.x, maxLS.y - minLS.y) * 0.5f;
        const float freshHalf = freshRaw * (1.0f + tuning.FreezeGuardBandFraction);
        const float magnitude = std::pow(2.0f, std::ceil(std::log2(std::max(freshHalf, 1e-3f))));
        const float band = magnitude * tuning.ExtentSnapBandFraction;
        const float freshSnapped = std::ceil(freshHalf / band) * band;
        if (he > freshSnapped + band && freshHalf <= he * kExtentShrinkHysteresis)
            return false;
    }

    // Footprint drift: a fresh side past the frozen side plus the band can lose
    // casters, so it refits. A frozen side past the fresh side plus the band
    // keeps casters that no receiver needs, so it refits too.
    if (casterReduction)
    {
        const Vector4 footprint =
            LightSpaceBoxToNdc(fresh.CasterBox, frozen.Fit.CenterXLS, frozen.Fit.CenterYLS, he);
        const Vector4& held = frozen.Footprint;
        const float allow = kFreezeFootprintDriftFraction;
        if (footprint.x < held.x - allow || footprint.y < held.y - allow || footprint.z > held.z + allow ||
            footprint.w > held.w + allow)
            return false;
        if (held.x < footprint.x - allow || held.y < footprint.y - allow || held.z > footprint.z + allow ||
            held.w > footprint.w + allow)
            return false;
    }

    // LOD drift: GPU LOD selection reads the frozen camera; bound the
    // distance error retained content can carry.
    const float64 lodBound =
        std::max(kFreezeLodDriftFraction * frozen.SliceFarDist, kFreezeLodDriftMinWorld);
    const Mathematics::Vector3F64 drift = cameraPos.ExactOffsetFrom(frozen.CameraPos);
    if (drift.LengthSquared() > lodBound * lodBound)
        return false;

    return true;
}

ShadowMapRenderFeature::CascadeFitBounds ShadowMapRenderFeature::SliceFitBounds(
    const Matrix4x4& lightRot, const Vector3 sliceCornersRel[8], const SceneBoundsRel* sceneBounds)
{
    // Clamped BEFORE any extent or Z snapping: the fit's minimum Z is what the
    // near-plane back-extension is measured from, so a slice reaching past the
    // geometry would otherwise anchor the whole fit — and the back-extension
    // with it — to empty space, leaving the casters outside.
    CascadeFitBounds bounds{};
    ComputeClampedLightSpaceBounds(lightRot, sliceCornersRel, sceneBounds, bounds.Box.min,
                                   bounds.Box.max);
    ComputeClampedLightSpaceSphere(lightRot, sliceCornersRel, sceneBounds, bounds.SphereRadius,
                                   bounds.SphereCenterXLS, bounds.SphereCenterYLS);
    return bounds;
}

const ShadowReceiverMeasurement* ShadowMapRenderFeature::UsableReceivers(
    const ShadowReceiverMeasurement* receivers,
    const ShadowReceiverMeasurement::Context& current) const
{
    // Close only: Stable and WorldTexel keep fits that do not follow the depth
    // buffer, which is the point of choosing them. Under another window the
    // measurement says nothing about the receivers at the new edges; the fit
    // keeps the slices until a measurement through this window lands.
    return receivers && receivers->Valid && m_Config.Projection == ShadowProjection::Close &&
                   ShadowReceiverSameWindow(receivers->Measured, current)
               ? receivers
               : nullptr;
}

bool ShadowMapRenderFeature::MeasuredToCurrentLightSpace(const ShadowReceiverMeasurement& measured,
                                                        const Matrix4x4& lightRot,
                                                        const Vector3Int& originSector,
                                                        Matrix4x4& out)
{
    const ShadowReceiverMeasurement::Context& context = measured.Measured;
    const Matrix4x4 measuredRot = CascadeLightRotation(context.LightDirection);
    const bool sameLight = std::memcmp(measuredRot.Data(), lightRot.Data(), 16 * sizeof(float)) == 0;
    const bool sameOrigin = context.RenderOriginSector[0] == originSector.x &&
                            context.RenderOriginSector[1] == originSector.y &&
                            context.RenderOriginSector[2] == originSector.z;
    if (sameLight && sameOrigin)
        return false;
    // Measured light space -> positions relative to the measuring origin ->
    // relative to this frame's origin -> this frame's light space. The sector
    // delta is an exact integer count of sectors.
    constexpr float kSectorSize = static_cast<float>(Mathematics::kWorldSectorSize);
    const Vector3 originShift{
        static_cast<float>(context.RenderOriginSector[0] - originSector.x) * kSectorSize,
        static_cast<float>(context.RenderOriginSector[1] - originSector.y) * kSectorSize,
        static_cast<float>(context.RenderOriginSector[2] - originSector.z) * kSectorSize};
    out = lightRot * Mathematics::MakeTranslation(originShift) * Mathematics::Transpose(measuredRot);
    return true;
}

float ShadowMapRenderFeature::ReceiverMarginWorld() const
{
    // The receiver offsets its lookup along its normal by at most the authored
    // normal bias (GE_ShadowNormalBiasWorld), and PCSS filters up to the
    // penumbra ceiling around it (0 = the shader's automatic ceiling).
    const float penumbraCeiling =
        m_PcssMaxPenumbra > 0.0f ? m_PcssMaxPenumbra : kPcssMaxPenumbraWorldAuto;
    return std::max(m_Config.NormalBias, 0.0f) + penumbraCeiling + kReceiverMotionAllowanceWorld;
}

float ShadowMapRenderFeature::ReceiverReachWorld(float halfExtent) const
{
    // The filter's reach is in texels of the box being fitted; it is sized from
    // the extent the box is fitted to, which the fit only rounds up.
    const float marginWorld = ReceiverMarginWorld();
    const float texel =
        2.0f * (halfExtent + marginWorld) / static_cast<float>(std::max(m_Config.Resolution, 1u));
    return marginWorld + kReceiverFilterReachTexels * texel;
}

float ShadowMapRenderFeature::CascadeBlendBand(const CascadeFrameData& frame, uint32_t cascadeIndex)
{
    if (cascadeIndex + 1 >= frame.NumCascades)
        return 0.0f;
    const float start = cascadeIndex == 0 ? 0.0f : frame.SplitDistances[cascadeIndex - 1];
    return (frame.SplitDistances[cascadeIndex] - start) * kCascadeBlendFraction;
}

ShadowMapRenderFeature::CameraReaderFrustum ShadowMapRenderFeature::MakeCameraReaderFrustum(
    const Rendering::CameraData& camera, const Matrix4x4& invViewProjRel, const CascadeEyeReaderSquare* square)
{
    CameraReaderFrustum readers{};
    ExtractFrustumCornersWS(invViewProjRel, readers.CornersRel);
    ExtractNearFarLH_ZO(camera.proj, readers.NearPlane, readers.FarPlane);
    readers.EyeRel = CameraEyeRelativeToOrigin(camera);
    if (square != nullptr && square->HalfExtentWorld > 0.0f)
    {
        readers.SquareHalfExtent = square->HalfExtentWorld;
        readers.SquareHeight = square->Height;
    }
    return readers;
}

void ShadowMapRenderFeature::SetEyeReaderSquares(std::span<const CascadeEyeReaderSquare> squares)
{
    m_EyeReaderSquares.assign(squares.begin(), squares.end());
}

const CascadeEyeReaderSquare* ShadowMapRenderFeature::FindEyeReaderSquare(
    Rendering::ViewId viewId) const
{
    const auto it = std::find_if(m_EyeReaderSquares.begin(), m_EyeReaderSquares.end(),
                                 [viewId](const CascadeEyeReaderSquare& square) { return square.View == viewId; });
    return it != m_EyeReaderSquares.end() ? &*it : nullptr;
}

ShadowMapRenderFeature::CameraReaderFrustum ShadowMapRenderFeature::MoveCameraReaderFrustum(
    const CameraReaderFrustum& readers, const Matrix4x4& motionRel)
{
    CameraReaderFrustum moved = readers;
    for (Vector3& corner : moved.CornersRel)
        corner = motionRel.TransformPoint(corner);
    moved.EyeRel = motionRel.TransformPoint(readers.EyeRel);
    return moved;
}

uint32_t ShadowMapRenderFeature::MotionServedFrames() const
{
    return m_MotionCap != 0 ? m_MotionMaxAge : 0u;
}

Matrix4x4 ShadowMapRenderFeature::FindCameraStep(Rendering::ViewId viewId) const
{
    const auto it = m_ViewFits.find(viewId);
    return it != m_ViewFits.end() ? it->second.CameraStepRel : Matrix4x4::Identity();
}

void ShadowMapRenderFeature::CascadeReaderDepthRange(const CascadeFrameData& frame, uint32_t c, float& depthLo,
                                                     float& depthHi)
{
    const uint32_t last = frame.NumCascades - 1;
    depthLo = c > 0 ? frame.SplitDistances[c - 1] - CascadeBlendBand(frame, c - 1) : 0.0f;
    depthHi = c == last ? frame.MaxShadowDistance : frame.SplitDistances[c];
}

uint32_t ShadowMapRenderFeature::CascadeReaderPointsNdc(
    const CameraReaderFrustum& readers, float depthLo, float depthHi, const Matrix4x4& lightVPRel,
    float orthoHalfExtent, std::span<Vector2, CascadeCasterOutline::kMaxPosePoints> out)
{
    // A fragment between two view depths lies inside the frustum between them, whose corners are on the frustum's
    // edges. No fragment lies past the near or the far plane.
    const float range = readers.FarPlane - readers.NearPlane;
    const float tLo = range > 0.0f ? Math::Clamp01((depthLo - readers.NearPlane) / range) : 0.0f;
    const float tHi = range > 0.0f ? Math::Clamp01((depthHi - readers.NearPlane) / range) : 1.0f;
    uint32_t count = 0;
    for (int i = 0; i < 4; ++i)
    {
        const Vector3& nearCorner = readers.CornersRel[i];
        const Vector3 edge = readers.CornersRel[i + 4] - nearCorner;
        out[count++] = LightNdcXY(lightVPRel, nearCorner + edge * tLo);
        out[count++] = LightNdcXY(lightVPRel, nearCorner + edge * tHi);
    }
    // A sun glare column outside the cascade reads it as clear (GE_SunGlareCascadeLit).
    const Vector2 eye = LightNdcXY(lightVPRel, readers.EyeRel);
    const float column = kSunGlareColumnReachWorld / orthoHalfExtent;
    if (eye.x - column <= 1.0f && eye.x + column >= -1.0f && eye.y - column <= 1.0f && eye.y + column >= -1.0f)
    {
        out[count++] = Vector2{eye.x - column, eye.y - column};
        out[count++] = Vector2{eye.x + column, eye.y - column};
        out[count++] = Vector2{eye.x + column, eye.y + column};
        out[count++] = Vector2{eye.x - column, eye.y + column};
    }
    // The declared square, horizontal at its height around the eye, where it overlaps the cascade.
    if (readers.SquareHalfExtent > 0.0f)
    {
        const float half = readers.SquareHalfExtent;
        const Vector3 center{readers.EyeRel.x, readers.SquareHeight, readers.EyeRel.z};
        const std::array<Vector2, 4> corners{LightNdcXY(lightVPRel, center + Vector3{-half, 0.0f, -half}),
                                             LightNdcXY(lightVPRel, center + Vector3{half, 0.0f, -half}),
                                             LightNdcXY(lightVPRel, center + Vector3{half, 0.0f, half}),
                                             LightNdcXY(lightVPRel, center + Vector3{-half, 0.0f, half})};
        Vector2 low = corners[0];
        Vector2 high = corners[0];
        for (const Vector2& corner : corners)
        {
            low = Vector2{std::min(low.x, corner.x), std::min(low.y, corner.y)};
            high = Vector2{std::max(high.x, corner.x), std::max(high.y, corner.y)};
        }
        if (low.x <= 1.0f && high.x >= -1.0f && low.y <= 1.0f && high.y >= -1.0f)
        {
            for (const Vector2& corner : corners)
                out[count++] = corner;
        }
    }
    return count;
}

CascadeCasterOutline ShadowMapRenderFeature::BuildCasterOutline(const CameraReaderFrustum& readers,
                                                                const Matrix4x4& cameraStepRel, uint32_t servedFrames,
                                                                const CascadeFrameData& frame, uint32_t c,
                                                                const CascadeFit& fit,
                                                                const Vector4* footprintNdc) const
{
    assert(servedFrames < CascadeCasterOutline::kMaxReaderPoses);
    const float halfExtent = fit.OrthoHalfExtent;
    if (!(halfExtent > kMinCullHalfExtent))
        return {};
    const float driftNdc = m_FitFreezeEnabled ? kFreezeFootprintDriftFraction : 0.0f;
    // The rectangle that the footprint planes keep (TightenCascadeSidePlanes), else the cascade's box.
    Vector4 rect{-1.0f, -1.0f, 1.0f, 1.0f};
    if (footprintNdc != nullptr)
    {
        const Vector4 widened{std::max(-1.0f, footprintNdc->x - driftNdc), std::max(-1.0f, footprintNdc->y - driftNdc),
                              std::min(1.0f, footprintNdc->z + driftNdc), std::min(1.0f, footprintNdc->w + driftNdc)};
        if (widened.x < widened.z && widened.y < widened.w)
            rect = widened;
    }
    float depthLo = 0.0f;
    float depthHi = 0.0f;
    CascadeReaderDepthRange(frame, c, depthLo, depthHi);
    // The pose that draws, then each served frame's pose at the camera's last step: constant velocity.
    std::array<Vector2, CascadeCasterOutline::kMaxReaderPoints> points{};
    uint32_t count = 0;
    CameraReaderFrustum pose = readers;
    for (uint32_t frameAhead = 0; frameAhead <= servedFrames; ++frameAhead)
    {
        if (frameAhead > 0)
            pose = MoveCameraReaderFrustum(pose, cameraStepRel);
        // At most kMaxPosePoints per pose, so each pose's points fit after the poses before it.
        const std::span<Vector2, CascadeCasterOutline::kMaxPosePoints> posePoints(points.data() + count,
                                                                                 CascadeCasterOutline::kMaxPosePoints);
        count += CascadeReaderPointsNdc(pose, depthLo, depthHi, fit.VPRel, halfExtent, posePoints);
    }
    // A frozen fit is never reused with an outline, so the reader edges need no drift band.
    return BuildCascadeCasterOutline(std::span(points).first(count), ReceiverReachWorld(halfExtent) / halfExtent, rect);
}

namespace
{

// How far outside a reader edge of a held outline a place that this frame reads may lie, in light NDC: float rounding
// of the matrices that map it.
constexpr float kHeldOutlineToleranceNdc = 1.0e-4f;

} // namespace

bool ShadowMapRenderFeature::HeldOutlineServesReaders(const CascadeCasterOutline& held, const Matrix4x4& heldVPRel,
                                                      float heldHalfExtent, const CameraReaderFrustum& readers,
                                                      const CascadeFrameData& frame, uint32_t c) const
{
    if (held.EdgeCount == 0)
        return true;
    if (!(heldHalfExtent > kMinCullHalfExtent))
        return false;
    // The places that this frame's readers sample, with a lookup's reach, in the held depth. A place outside the held
    // map reads lit whatever the cull drew, so only the part inside the map is tested.
    float depthLo = 0.0f;
    float depthHi = 0.0f;
    CascadeReaderDepthRange(frame, c, depthLo, depthHi);
    std::array<Vector2, CascadeCasterOutline::kMaxPosePoints> points{};
    const uint32_t count = CascadeReaderPointsNdc(readers, depthLo, depthHi, heldVPRel, heldHalfExtent, points);
    return CascadeCasterOutlineHolds(held, std::span(points).first(count),
                                     ReceiverReachWorld(heldHalfExtent) / heldHalfExtent,
                                     Vector4{-1.0f, -1.0f, 1.0f, 1.0f}, kHeldOutlineToleranceNdc);
}

bool ShadowMapRenderFeature::RetainedLayersServeReaders(const CascadeContentFit& depth, const CascadeContentFit* tint,
                                                        const CascadeFrameData& frame, uint32_t c,
                                                        const CameraReaderFrustum& readers) const
{
    // The tint twin keeps the depth layer's fit (the pair defers only in lockstep), so both outlines read through it.
    // An outline drawn relative to another render origin is not compared: the layer draws.
    const bool sameOrigin = depth.Sector == frame.RenderOriginSector;
    for (const CascadeContentFit* layer : {&depth, tint})
    {
        if (layer == nullptr || !layer->Valid || layer->CasterOutline.EdgeCount == 0)
            continue;
        if (!sameOrigin || !HeldOutlineServesReaders(layer->CasterOutline, depth.LightVPRel, depth.OrthoHalfExtent,
                                                     readers, frame, c))
            return false;
    }
    return true;
}

bool ShadowMapRenderFeature::NarrowFitToReceivers(const ShadowReceiverMeasurement& measured,
                                                  const CascadeFrameData& frame,
                                                  uint32_t cascadeIndex,
                                                  const ShadowReceiverMeasurement::Context& current,
                                                  const Matrix4x4* measuredToCurrent,
                                                  CascadeFitBounds& bounds) const
{
    float depthLo = 0.0f;
    float depthHi = 0.0f;
    CascadeReaderDepthRange(frame, cascadeIndex, depthLo, depthHi);
    // Depths the reduce did not bin (the shadow distance grew since it
    // measured) hold receivers it never saw.
    if (depthHi > measured.Measured.BinFar * (1.0f + 1e-4f))
        return false;

    AABB receivers = GatherShadowReceivers(measured, depthLo, depthHi, current, measuredToCurrent);
    if (receivers.IsEmpty())
        return false;
    const float lateral = ReceiverReachWorld(
        std::max(receivers.max.x - receivers.min.x, receivers.max.y - receivers.min.y) * 0.5f);
    receivers.Inflate(Vector3{lateral, lateral, ReceiverMarginWorld()});
    const AABB narrowed = AABB::Intersection(bounds.Box, receivers);
    if (narrowed.IsEmpty())
        return false;
    bounds.Box = narrowed;
    // The casters are culled to the receivers' reach, not to the slice: a
    // receiver at the slice's edge reads past it.
    bounds.CasterBox = receivers;
    return true;
}

void ShadowMapRenderFeature::HoldAirInFrontOfCascade0(const ShadowReceiverMeasurement& measured,
                                                      float sliceStart,
                                                      const ShadowReceiverMeasurement::Context& current,
                                                      const Matrix4x4* measuredToCurrent,
                                                      const AABB& fromNear, CascadeFitBounds& bounds)
{
    // No filter reach around the air, as none around the slice: the box holds
    // what cascade 0 is selected for. The box a slice from the near plane fits,
    // and the eye, bound that air in the current frame, so a lagging
    // measurement widened by the camera's motion never grows the box past them.
    const AABB air = AABB::Intersection(
        fromNear, GatherShadowReceivers(measured, 0.0f, sliceStart, current, measuredToCurrent));
    bounds.Box.Expand(air);
}

ShadowMapRenderFeature::CascadeFit ShadowMapRenderFeature::ComputeCascadeLightVP(
    const CascadeFitBounds& bounds, const Vector3& lightDir,
    uint32_t resolution, Rendering::ViewId viewId, uint32_t cascadeIdx,
    const Vector3Int& originSector, float worldTexelBase, float guardBandFraction, const TexelGridAnchor& grid)
{
    // Build the light view matrix orientation. lightDir points from light
    // toward scene; the shadow camera looks down +ld in light space.
    const Vector3 ld = lightDir.Normalize();

    // `bounds` is what the box must hold, in light space (rotation-only, light
    // at the origin): a tight 2D AABB for the ortho extents and a Z range for
    // the depth extent. A tight AABB beats the bounding-sphere fit by 30-50% in
    // width x height — those texels were spent on empty area.
    //
    // Every light-space quantity is render-origin-relative, which is what keeps
    // the centre texel snap honest: it needs |centerLS| / texelWorldSize inside
    // fp32's exactly-representable integer range, and at world magnitude that
    // quotient reaches ~1.6e8, where one ULP is 16 texels.
    // CanReuseFrozenCascadeFit judges the frozen record against the same bounds.
    const Matrix4x4 lightRot = CascadeLightRotation(ld);
    const Vector3 minLS = bounds.Box.min;
    const Vector3 maxLS = bounds.Box.max;

    // Stable: the slice's bounding-SPHERE radius, invariant to camera rotation.
    // Close: a tight light-space AABB, squared with max() so worldPerTexel stays
    // uniform in X and Y and the per-cascade kernel scale
    // (ge_shadowPcssCascades.x) remains a single scalar.
    //
    // CanReuseFrozenCascadeFit MUST pick the same source. If it derives an AABB
    // half-extent while the fit emitted a sphere one, the frozen box looks
    // permanently oversize (sphere >= AABB always), the shrink refit trips every
    // frame, and the stability fix becomes continuous refitting.
    const float sphereRadius = bounds.SphereRadius;
    const float sphereCenterXLS = bounds.SphereCenterXLS;
    const float sphereCenterYLS = bounds.SphereCenterYLS;
    const bool stable = m_Config.Projection == ShadowProjection::Stable;
    const bool worldTexel = m_Config.Projection == ShadowProjection::WorldTexel;

    // WorldTexel: the extent is AUTHORED, so everything below that exists to stop
    // a fitted extent from drifting — the guard band, the power-of-two band snap,
    // the shrink hysteresis — has nothing to act on and is skipped. The extent is
    // already the most stable value it can be: a constant.
    float halfExtent;
    if (worldTexel)
    {
        // The SAME resolved base ComputeSplits used. Re-resolving AUTO here
        // would let the extents and the splits disagree whenever the solve's
        // inputs shifted between the two calls.
        halfExtent = 0.5f * static_cast<float>(resolution) *
                     CascadeTexelSizeFrom(worldTexelBase, m_Config.CascadeTexelRatio, cascadeIdx);
    }
    else
    {
        halfExtent = stable ? sphereRadius
                            : std::max((maxLS.x - minLS.x) * 0.5f, (maxLS.y - minLS.y) * 0.5f);

        // Fit-freeze guard band: inflate the raw extent before snapping so the
        // frozen box carries at least this fraction of slice travel budget per
        // side (0 under GE_SHADOW_FIT_FREEZE=0 — the exact pre-freeze fit).
        halfExtent *= (1.0f + guardBandFraction);
    }

    // Rotation-stability snap. Camera rotations rotate the frustum slice
    // corners in light space, which shifts the AABB extent. The previous
    // snap (1/16 m absolute) wasn't enough — for a cascade with a 5 m
    // halfExtent, rotation-induced extent drift of just a few cm crosses
    // multiple snap boundaries and produces visible shimmer downstream
    // (worldPerTexel changes => every shadow sample re-samples a different
    // world point => "slight rotations completely change the results").
    //
    // Use a fractional-power band: the band width is 12.5% of the next
    // power-of-two larger than halfExtent. This auto-scales per cascade
    // (cascade 0 ~5 m -> 1 m bands; cascade 3 ~150 m -> 32 m bands) so
    // rotation drifts within a band stay on the same snapped value, and
    // wasted-texel area is bounded to ~26.5% worst-case.
    //
    // Then layer hysteresis on top: if the new raw halfExtent is up to
    // 15% smaller than the previously-snapped value, reuse the previous
    // bucket. This prevents SDSM-driven slow extent shrinkage from
    // oscillating across a band edge frame after frame.
    if (!worldTexel)
    {
        const float magnitude = std::pow(2.0f, std::ceil(std::log2(std::max(halfExtent, 1e-3f))));
        const float band = magnitude * GetCascadeFitTuning(cascadeIdx).ExtentSnapBandFraction;
        float snapped = std::ceil(halfExtent / band) * band;

        if (cascadeIdx < kMaxShadowCascades)
        {
            auto& slot = m_PrevSnappedHalfExtent[viewId];
            const float prev = slot[cascadeIdx];
            // Only snap-DOWN with hysteresis. If raw is GROWING past the
            // previous bucket, take the new bucket immediately so cascades
            // that need to expand (camera moves to reveal more scene) don't
            // lag behind.
            if (prev > 0.0f && halfExtent <= prev && halfExtent > prev * kExtentShrinkHysteresis)
                snapped = prev;
            slot[cascadeIdx] = snapped;
        }
        halfExtent = snapped;
    }

    // Z extent snap: snap minLS.z DOWN and maxLS.z UP to a Z-quantum
    // proportional to halfExtent. Without this, sub-percent rotation-
    // induced drift in minLS.z / maxLS.z perturbs every stored depth
    // value through the polynomial encode (z, z², z³, z⁴) used by MSM4
    // and produces visible shimmer. PCF / PCSS tolerates this through
    // binary depth comparison; MSM does not. The X/Y halfExtent snap
    // above handles the orthographic frustum width; this is the matching
    // Z-axis stabilizer. Done before centerZLS computation so the center
    // is consistent with the snapped Z bounds.
    const float zQuantum = std::max(halfExtent * 0.0625f, 1e-3f);
    const float minZSnapped = std::floor(minLS.z / zQuantum) * zQuantum;
    // Freeze guard band on the far depth bound too: light-space Z of the
    // slice drifts under camera motion just like XY, and a refit forced by a
    // few centimetres of Z drift would defeat the XY budget.
    const float maxZSnapped =
        std::ceil((maxLS.z + halfExtent * guardBandFraction) / zQuantum) * zQuantum;

    // Frustum-slice center in light space. Snap to the view's texel grid
    // (TexelGridAnchor) to prevent sub-texel translation drift (shadow edge crawling).
    // Under Stable the centre is the SPHERE centre, not the AABB midpoint: the
    // extent is the sphere radius, and containment only holds if the box is
    // centred on the point that radius was measured from.
    // WorldTexel centres on the sphere centre for the same reason Stable does:
    // containment only holds if the box is centred on the point its extent was
    // measured against — and the derived splits sized this cascade so the slice
    // sphere fits inside the authored box.
    const bool useSphereCentre = stable || worldTexel;
    float centerXLS = useSphereCentre ? sphereCenterXLS : (minLS.x + maxLS.x) * 0.5f;
    float centerYLS = useSphereCentre ? sphereCenterYLS : (minLS.y + maxLS.y) * 0.5f;
    float centerZLS = (minZSnapped + maxZSnapped) * 0.5f;
    const float texelWorldSize = (2.0f * halfExtent) / static_cast<float>(resolution);
    const Mathematics::Vector3F64 gridPointRel =
        TexelGridPointNearEye(grid.LightRot, grid.PhaseX, grid.PhaseY, grid.Eye, grid.Origin, texelWorldSize);
    const Vector3 gridPointLS = lightRot.TransformPoint(Vector3{static_cast<float>(gridPointRel.X),
                                                                static_cast<float>(gridPointRel.Y),
                                                                static_cast<float>(gridPointRel.Z)});
    centerXLS = gridPointLS.x + std::round((centerXLS - gridPointLS.x) / texelWorldSize) * texelWorldSize;
    centerYLS = gridPointLS.y + std::round((centerYLS - gridPointLS.y) / texelWorldSize) * texelWorldSize;

    // Convert the snapped light-space center back to the render-origin-relative
    // frame so we can place the shadow camera there.
    Matrix4x4 invRot = Mathematics::Inverse(lightRot);
    Vector4 snappedRel = invRot.Transform(Vector4{centerXLS, centerYLS, centerZLS, 1.0f});
    Vector3 center{snappedRel.x, snappedRel.y, snappedRel.z};

    // Pull the near plane back so casters that sit between the light and
    // the slice (off-screen casters) still write into the shadow map.
    // Scales with halfExtent so the back-pull stays proportional.
    float backExtension = halfExtent * kShadowFrustumExtension;
    float nearZLS = minZSnapped - backExtension;
    float farZLS  = maxZSnapped;
    float depthRange = farZLS - nearZLS;

    // Position the shadow camera at the light-space "near" of the slice
    // (after back-pull) along -ld and orient it toward +ld. Using halfExtent
    // as the camera-to-center back-distance keeps near=0 in light-clip space.
    // Render-origin-relative, like everything the fit derived.
    const Vector3 lightPosRel = center - ld * (centerZLS - nearZLS);

    Matrix4x4 lightProj = Mathematics::MakeOrthographicLH_ZO_ReverseZ(
        -halfExtent, halfExtent, -halfExtent, halfExtent, 0.0f, depthRange);

    // The relative VP is what the depth pass and the receivers use: its eye is local and its rotation is lightRot,
    // so a light that does not turn keeps the rows and the grid point on a texel edge. The world VP only feeds the
    // coarse scene-bounds cull (its translation carries ULP(|eye|)); in sector (0,0,0) it is a bit copy.
    Matrix4x4 lightVPRel = lightProj * MakeLightViewAtEye(lightRot, lightPosRel.x, lightPosRel.y, lightPosRel.z);
    Matrix4x4 lightVP = lightVPRel;
    if (originSector != Vector3Int{})
    {
        const double originX = static_cast<double>(originSector.x) * Mathematics::kWorldSectorSize;
        const double originY = static_cast<double>(originSector.y) * Mathematics::kWorldSectorSize;
        const double originZ = static_cast<double>(originSector.z) * Mathematics::kWorldSectorSize;
        lightVP = lightProj * MakeLightViewAtEye(lightRot, lightPosRel.x + originX, lightPosRel.y + originY,
                                                 lightPosRel.z + originZ);
    }
    double shiftX = 0.0;
    double shiftY = 0.0;
    ClipShiftToTexelGrid(lightVPRel, resolution, gridPointRel, shiftX, shiftY);
    ShiftClipTranslation(lightVPRel, shiftX, shiftY);
    ShiftClipTranslation(lightVP, shiftX, shiftY);

    CascadeFit fit{lightVP, lightVPRel, halfExtent, depthRange};
    // Light-space internals for the fit-freeze coverage test, in the SAME
    // render-origin-relative light basis the freeze re-derives them in. Safe
    // across a rebase because CanReuseFrozenCascadeFit refuses reuse outright on
    // any sector change, so a frozen record's frame never shifts under it.
    fit.CenterXLS = centerXLS;
    fit.CenterYLS = centerYLS;
    fit.NearZLS = nearZLS;
    fit.FarZLS = farZLS;
    return fit;
}

void ShadowMapRenderFeature::SelectCascadeSamplingFit(const CascadeContentFit* fit,
                                                      const CascadeFrameData& frame,
                                                      uint32_t cascadeIndex, float resolution,
                                                      Matrix4x4& outShadowVP,
                                                      float& outWorldPerTexel, float& outDepthSpan)
{
    const CascadeContentFit* cf = (fit && fit->Valid) ? fit : nullptr;
    // ge_shadowVP is the CAMERA-RELATIVE cascade VP: the receiver samples it
    // with the fragment's render-origin-relative position (vPosRel), matching
    // the depth pass which rasterized casters through the same relative VP.
    // In sector (0,0,0) it is a bit copy of LightVP.
    if (cf)
    {
        // The retained layer's own rasterizing matrix, bit-for-bit — never
        // re-derived from the world-space fit, whose fp32 translation at
        // planetary magnitude is coarser than a shadow texel (#660 shadow
        // follow-up). A sector step during the deferral window re-anchors it
        // with the delta exact in double from the integer sectors.
        outShadowVP = PostmultiplyTranslationBySectorDelta(cf->LightVPRel, cf->Sector, frame.RenderOriginSector);
    }
    else
    {
        outShadowVP = frame.LightVPRel[cascadeIndex];
    }
    // worldPerTexel saves the shader a per-pixel divide; depthSpan maps an NDC-depth delta to world
    // space (depth is linear under an orthographic projection). Both follow the content fit, as the
    // matrix does. A resolution of 0 gives a texel of 0, which the PCSS kernel width skips.
    outWorldPerTexel = WorldPerTexel(cf ? cf->OrthoHalfExtent : frame.OrthoHalfExtent[cascadeIndex],
                                     static_cast<uint32_t>(resolution));
    outDepthSpan = cf ? cf->DepthSpan : frame.DepthSpan[cascadeIndex];
}

float ShadowMapRenderFeature::PcssWidestKernelTexels(Rendering::ViewId viewId,
                                                     const CascadeFrameData& frame,
                                                     uint32_t cascadeCount) const
{
    const float capWorld =
        GetPcssMaxPenumbra() > 0.0f ? GetPcssMaxPenumbra() : kPcssMaxPenumbraWorldAuto;
    const std::array<CascadeContentFit, kMaxShadowCascades>* contentFits = nullptr;
    if (const auto it = m_CascadeContentFit.find(viewId); it != m_CascadeContentFit.end())
        contentFits = &it->second;
    const float resolution = static_cast<float>(GetConfig().Resolution);
    float widest = 1.0f;
    for (uint32_t i = 0; i < cascadeCount && i < kMaxShadowCascades; ++i)
    {
        Matrix4x4 shadowVP;
        float worldPerTexel = 0.0f;
        float depthSpan = 0.0f;
        SelectCascadeSamplingFit(contentFits ? &(*contentFits)[i] : nullptr, frame, i, resolution,
                                 shadowVP, worldPerTexel, depthSpan);
        if (worldPerTexel > 0.0f)
            widest = std::max(widest, capWorld / worldPerTexel);
    }
    return widest;
}

float ShadowMapRenderFeature::ResolveTemporalNoisePhase(const RenderServices& rs,
                                                        Rendering::ViewId viewId,
                                                        uint32_t frameIndex)
{
    constexpr uint32_t kTemporalNoisePhaseMask = 63u; // Mod 64 preserves fp32 fract precision.
    const auto* antiAliasing = rs.Views().FindViewAntiAliasing(viewId);
    const bool taaActive = antiAliasing && antiAliasing->Enabled && antiAliasing->Mode == AntiAliasingMode::TAA;
    return taaActive ? static_cast<float>(frameIndex & kTemporalNoisePhaseMask) : 0.0f;
}

ShadowFilterQuality ShadowMapRenderFeature::ResolveRequestedFilterQuality(
    const RenderServices& rs, Rendering::ViewId viewId) const
{
    const auto* view = rs.Views().FindViewDesc(viewId);
    if (view)
    {
        const auto& settings = rs.GetWorldShadowSettings(view->worldId);
        if (settings.HasOverride)
        {
            static_assert(static_cast<int>(Components::DirectionalShadowFilter::DilatedPCF) ==
                              static_cast<int>(ShadowFilterQuality::DPCF),
                          "DirectionalShadowFilter must mirror ShadowFilterQuality values");
            return static_cast<ShadowFilterQuality>(static_cast<int>(settings.Filter));
        }
    }
    return GetFilterQuality();
}

ShadowFilterQuality ShadowMapRenderFeature::ResolveEffectiveFilterQuality(
    RenderServices& rs, Rendering::ViewId viewId) const
{
    // Raw depth comes through the bindless layer views, or under the compat shader
    // profile through ge_shadowMapRaw, a second read-only binding of the cascade
    // array (shadow_sampling.glsl).
    const bool rawDepthReadable = rs.Textures().IsBindlessEnabled() || Rendering::IsCompatShaderProfile();
    const bool preferStableFiltering =
        rs.GetDevice() && rs.GetDevice()->GetCapabilities().prefersStableShadowFiltering;

    ShadowFilterQuality quality = ResolveRequestedFilterQuality(rs, viewId);

    // MSM4 shades from the frame after the view's first moments import: this resolve runs before the
    // MSM node imports the array, so a first MSM4 frame, and the first frame back after a switch away,
    // shade through the PCSS chain below.
    if (quality == ShadowFilterQuality::MSM4 && !m_MsmMomentsByView.contains(viewId))
        quality = ShadowFilterQuality::PCSS;

    // PCSS and DPCF both read raw depth; without a way to, or on a device whose
    // driver prefers stable filtering, they are Poisson PCF. DPCF demotes straight to Poisson rather than to PCSS: it
    // exists to be CHEAPER than PCSS, so silently promoting it would invert the
    // reason a project selected it.
    if ((quality == ShadowFilterQuality::PCSS || quality == ShadowFilterQuality::DPCF) &&
        (!rawDepthReadable || preferStableFiltering))
        quality = ShadowFilterQuality::PoissonPCF;

    return quality;
}

void ShadowMapRenderFeature::BuildShadowDataGPU(const CascadeFrameData& cascadeFrame,
                                                     Rendering::ViewId viewId,
                                                     RenderServices& rs,
                                                     RenderGraph::RGFrame& rgFrame,
                                                     uint32_t frameIndex,
                                                     ShadowDataGPU& out)
{
    out = ShadowDataGPU{};

    // "No pyramid" is NEGATIVE, not zero — zero is a legal-looking bindless
    // index. Written before anything can publish a real one, so every path out
    // of this function that does not register the pyramid leaves the shader
    // running the unaccelerated PCSS filter.
    for (uint32_t i = 0; i < kMaxShadowCascades; ++i)
        out.shadowPcssPyramid[i][0] = -1.0f;

    const float resolution = static_cast<float>(std::max(1u, m_Config.Resolution));

    // Content-fit invariant: receivers must transform by the fit of the depth
    // content ACTUALLY retained in each cascade layer — the snapshot committed
    // when the layer last rendered. On a frame where the cascade rendered (or
    // the static cache skipped it byte-identically) the snapshot IS this
    // frame's LightVPRel and uploads bit-for-bit, so the always-render path is
    // unchanged. Only a motion-deferred cascade diverges: its older rel fit is
    // re-anchored to the CURRENT origin (a sector step during the deferral
    // window is absorbed by the exact integer-sector delta) so the fragment's
    // vPosRel keys into the retained layer's texels instead of swimming with
    // the current fit. Slots with no snapshot (first frames, post-invalidate,
    // standalone test calls) fall back to the current fit — those slots render
    // this frame anyway (FirstRender is a correctness class). Split distances
    // stay CURRENT: they only select the cascade, and retained content covers
    // the old slice plus the fit's overlap margins.
    const std::array<CascadeContentFit, kMaxShadowCascades>* contentFits = nullptr;
    if (const auto cfIt = m_CascadeContentFit.find(viewId); cfIt != m_CascadeContentFit.end())
        contentFits = &cfIt->second;

    for (uint32_t i = 0; i < cascadeFrame.NumCascades && i < kMaxShadowCascades; ++i)
    {
        // x = world-per-texel, y = depth span (both content-fit-following, see
        // SelectCascadeSamplingFit).
        SelectCascadeSamplingFit(contentFits ? &(*contentFits)[i] : nullptr, cascadeFrame, i,
                                 resolution, out.shadowVP[i],
                                 out.shadowPcssCascades[i][0], out.shadowPcssCascades[i][1]);
        out.shadowSplits[i] = cascadeFrame.SplitDistances[i];
        // w = tan(half angular diameter), dimensionless. Uniform across
        //     cascades: a light's angular size does not depend on which cascade
        //     a fragment lands in. The shader multiplies it by a world-space
        //     depth delta to get the penumbra width.
        out.shadowPcssCascades[i][3] = cascadeFrame.ShadowTanHalfAngle;
    }

    out.shadowParams[0] = cascadeFrame.DepthBias;
    out.shadowParams[1] = cascadeFrame.NormalBias;
    out.shadowParams[2] = static_cast<float>(cascadeFrame.NumCascades);
    out.shadowParams[3] = cascadeFrame.MaxShadowDistance;

    // Sampling an unwritten reverse-Z cascade array (depth 1.0) fully shadows
    // the frame. When this frame declared no cascade pass, publish
    // numCascades=0 unless a live cascade array holds retained content.
    if (rgFrame.FrameIndex() == m_CascadeDeclareFrameIndex &&
        m_DeclaredCascadePassesThisFrame == 0)
    {
        bool anyValidFit = false;
        if (GetShadowMapTexture(viewId, rgFrame).IsValid())
        {
            if (const auto it = m_CascadeContentFit.find(viewId); it != m_CascadeContentFit.end())
            {
                for (const CascadeContentFit& fit : it->second)
                {
                    if (fit.Valid)
                    {
                        anyValidFit = true;
                        break;
                    }
                }
            }
        }
        if (!anyValidFit)
            out.shadowParams[2] = 0.0f;
    }

    out.shadowDebug[0] = static_cast<float>(static_cast<int>(GetDebugMode()));

    // Resolve final quality: user picks via FilterQuality; PCSS/MSM4 fall
    // back automatically when prerequisites aren't met. ResolveEffectiveFilterQuality
    // owns that chain and the pyramid declaration shares it, so the resource
    // build and the shader branch cannot disagree about the same frame.
    const ShadowFilterQuality effective = ResolveEffectiveFilterQuality(rs, viewId);
    int quality = static_cast<int>(effective);

    // Ahead of the quality branch and unconditional, because this call is the
    // pyramid's RELEASE point as much as its registration point. The pyramid is
    // a pooled persistent texture, and the pool DESTROYS one that has not been
    // imported for kPersistentMaxIdleFrames (300, ~5 s at 60 fps) — it does not
    // notify the consumers that registered views on it. Registered slots must
    // therefore never outlive the frames the pyramid is declared for: run this
    // only on PCSS frames and a switch away from PCSS strands four descriptors
    // pointing at views of an image the pool frees five seconds later.
    //
    // Reaching it on non-PCSS frames is what makes the release observe that,
    // since the state is zeroed once the pyramid stops declaring and the
    // stored physical no longer matches. Registering on a frame that then
    // demotes to Poisson costs four slots nothing samples for that frame, which
    // is the correct trade: the registration tracks the pyramid's EXISTENCE,
    // not the publish decision.
    const ShadowMinMaxPyramid::FrameState pyramid = m_MinMaxPyramid.StateFor(viewId, rgFrame);
    const PyramidBindlessIndices* pyramidIdx = EnsurePyramidBindlessTextures(viewId, rs, pyramid);

    if ((effective == ShadowFilterQuality::PCSS || effective == ShadowFilterQuality::DPCF) &&
        Rendering::IsCompatShaderProfile())
    {
        // The compat profile reads raw depth from ge_shadowMapRaw by cascade layer,
        // which the world pass binds whenever it binds the cascade array: no
        // indices to publish, and no pyramid (its reads are bindless too).
        out.shadowDebug[1] = 1.0f;
    }
    else if (effective == ShadowFilterQuality::PCSS || effective == ShadowFilterQuality::DPCF)
    {
        // Raw-depth bindless views exist for the two filters that need depth
        // VALUES via texelFetch rather than hardware compare results: the PCSS
        // blocker search, and DPCF's per-tap occluder-distance accumulation.
        // Register them (and publish the indices) only when one of those is
        // actually dispatched — every other quality mode filters purely through
        // the comparison sampler, and the raw layer views never need to exist.
        if (const PcssBindlessIndices* rawDepthIdx =
                EnsurePcssBindlessTextures(viewId, rs, rgFrame))
        {
            for (uint32_t i = 0; i < cascadeFrame.NumCascades && i < kMaxShadowCascades; ++i)
                out.shadowPcssCascades[i][2] = static_cast<float>(rawDepthIdx->Indices[i]);
            // Raw-depth-ready flag: gates BOTH the PCSS and DPCF shader branches.
            out.shadowDebug[1] = 1.0f;

            // The pyramid is a separate accelerator, not a consequence of PCSS
            // being active: an MSM4-without-moments promotion reaches here on a
            // frame the pyramid was never declared for, and the pyramid itself
            // declines whenever its cascade depth is unavailable. Both report
            // zero levels, and both must keep the sentinel.
            if (pyramidIdx)
            {
                for (uint32_t i = 0; i < pyramid.Layers && i < kMaxShadowCascades; ++i)
                {
                    out.shadowPcssPyramid[i][0] = static_cast<float>(pyramidIdx->Indices[i]);
                    out.shadowPcssPyramid[i][1] = static_cast<float>(pyramid.Levels);
                    out.shadowPcssPyramid[i][2] =
                        static_cast<float>(ShadowMinMaxPyramid::kBaseDownshift);
                }
            }
        }
        else if (out.shadowParams[2] > 0.0f)
        {
            // Bindless registration failed with active cascades — fall through to
            // Poisson. Without cascades, keep PCSS/DPCF quality for the terrain's
            // soft shadow edge.
            quality = static_cast<int>(ShadowFilterQuality::PoissonPCF);
        }
    }

    out.shadowDebug[2] = ResolveTemporalNoisePhase(rs, viewId, frameIndex);
    out.shadowDebug[3] = static_cast<float>(quality);

    out.shadowPcss[0] = GetPoissonSoftness();
    // shadowPcss[1] = PCSS / Poisson disk tap count. Sent as float (cast to int
    // and clamped to [8, 64] in the shader).
    out.shadowPcss[1] = static_cast<float>(GetPcssTapCount());
    out.shadowPcss[2] = GetPcssMaxPenumbra();
    out.shadowPcss[3] = IsPcssReceiverPlaneBias() ? 1.0f : 0.0f;

    out.shadowFilterParams[0] = static_cast<float>(static_cast<int>(GetDitherBasis()));
    const auto* view = rs.Views().FindViewDesc(viewId);
    out.shadowFilterParams[1] = view
        ? rs.GetWorldShadowSettings(view->worldId).DistanceFadeFraction
        : Components::ShadowSettingsEffect{}.DistanceFadeFraction;
    out.shadowFilterParams[2] = 0.0f;
    out.shadowFilterParams[3] = 0.0f;

    WriteTerrainShadowMap(viewId, rs, rgFrame.FrameIndex(), out);
    WriteCloudShadowMap(viewId, rs, rgFrame.FrameIndex(), out);
}

ShadowMapRenderFeature::PublishedTerrainShadow& ShadowMapRenderFeature::TerrainShadowEntry(ViewId viewId)
{
    for (PublishedTerrainShadow& entry : m_TerrainShadows)
        if (entry.View == viewId)
            return entry;
    m_TerrainShadows.push_back({});
    m_TerrainShadows.back().View = viewId;
    return m_TerrainShadows.back();
}

void ShadowMapRenderFeature::PublishTerrainShadowMap(ViewId viewId, uint64_t frameStamp,
                                                     const TerrainShadowMap& map, RenderServices& rs)
{
    TrackViewReleases(rs);
    PublishedTerrainShadow& entry = TerrainShadowEntry(viewId);
    entry.HasMap = true;
    entry.MapStamp = frameStamp;
    entry.Map = map;
    // ShadowData already built for this frame (ShadowMap declared before the terrain): write the
    // terrain's words into it now.
    if (entry.Upload && entry.UploadStamp == frameStamp)
        WriteTerrainShadowMap(viewId, rs, frameStamp, *entry.Upload);
}

void ShadowMapRenderFeature::AttachShadowDataUpload(ViewId viewId, uint64_t frameStamp, ShadowDataGPU* upload,
                                                    RenderServices& rs)
{
    TrackViewReleases(rs);
    PublishedTerrainShadow& entry = TerrainShadowEntry(viewId);
    entry.Upload = upload;
    entry.UploadStamp = frameStamp;
    ForgetStaleCloudShadow(viewId, frameStamp, rs);
}

void ShadowMapRenderFeature::PublishCloudShadowMap(ViewId viewId, uint64_t frameStamp, const CloudShadowMap& map,
                                                   RenderServices& rs)
{
    TrackViewReleases(rs);
    auto entry = std::ranges::find(m_CloudShadows, viewId, &PublishedCloudShadow::View);
    if (entry != m_CloudShadows.end() && entry->Map.Texture != map.Texture)
    {
        // The slot goes before the texture it names: the pool may hand the same handle id out again.
        rs.Textures().InvalidateBindless(entry->Map.Texture);
        m_CloudShadows.erase(entry);
        entry = m_CloudShadows.end();
    }
    if (entry == m_CloudShadows.end())
    {
        const uint32_t index = rs.Textures().GetBindlessIndex(map.Texture);
        if (index == 0u)
            return;
        entry = m_CloudShadows.insert(m_CloudShadows.end(), PublishedCloudShadow{.View = viewId, .BindlessIndex = index});
    }
    entry->MapStamp = frameStamp;
    entry->Map = map;
    // ShadowData already built for this frame: write the words into it now.
    if (const PublishedTerrainShadow& upload = TerrainShadowEntry(viewId);
        upload.Upload && upload.UploadStamp == frameStamp)
        WriteCloudShadowMap(viewId, rs, frameStamp, *upload.Upload);
}

void ShadowMapRenderFeature::ForgetStaleCloudShadow(ViewId viewId, uint64_t frameStamp, RenderServices& rs)
{
    const auto entry = std::ranges::find(m_CloudShadows, viewId, &PublishedCloudShadow::View);
    if (entry == m_CloudShadows.end() || entry->MapStamp + 1 >= frameStamp)
        return;
    rs.Textures().InvalidateBindless(entry->Map.Texture);
    m_CloudShadows.erase(entry);
}

const CloudShadowMap* ShadowMapRenderFeature::FindCloudShadowMap(ViewId viewId, uint64_t frameStamp) const
{
    const auto entry = std::ranges::find(m_CloudShadows, viewId, &PublishedCloudShadow::View);
    return entry != m_CloudShadows.end() && entry->MapStamp == frameStamp ? &entry->Map : nullptr;
}

void ShadowMapRenderFeature::WriteCloudShadowMap(ViewId viewId, RenderServices& rs, uint64_t frameStamp,
                                                 ShadowDataGPU& out) const
{
    const auto entry = std::ranges::find(m_CloudShadows, viewId, &PublishedCloudShadow::View);
    if (entry == m_CloudShadows.end() || entry->MapStamp != frameStamp)
        return;
    const CloudShadowMap& map = entry->Map;
    const CloudShadowProjection& projection = map.Projection;
    // The receivers shade in the render-origin-relative frame, so the map's place is rebased the same way, in double.
    const Mathematics::Vector3 center = ViewRelativePoint(rs.Views().ResolveCameraData(viewId), projection.Center);
    out.cloudShadowPlane = Mathematics::Vector4(projection.ShearX, projection.ShearZ, center.y,
                                                1.0f / std::max(map.LayerThickness, 1.0f));
    out.cloudShadowMap = Mathematics::Vector4(center.x, center.z, 1.0f / projection.Span, map.Strength);
    out.cloudShadowSource[0] = entry->BindlessIndex;
    out.cloudShadowSource[1] = kCloudShadowMapSide;
}

void ShadowMapRenderFeature::TrackViewReleases(RenderServices& rs)
{
    if (!m_ViewReleased)
        m_ViewReleased = rs.Views().RegisterViewReleased([this, &rs](ViewId viewId) { ReleaseView(viewId, rs); });
}

void ShadowMapRenderFeature::ReleaseView(ViewId viewId, RenderServices& rs)
{
    const auto shadowMap = m_ShadowMapByView.find(viewId);
    // Invalidate the bindless slots before their textures go: each slot names a view of one.
    if (m_PcssBindlessByView.erase(viewId) != 0 && shadowMap != m_ShadowMapByView.end() &&
        shadowMap->second.Physical.IsValid())
        rs.Textures().InvalidateBindless(shadowMap->second.Physical);
    if (const auto pyramid = m_PyramidBindlessByView.find(viewId); pyramid != m_PyramidBindlessByView.end())
    {
        rs.Textures().InvalidateBindless(pyramid->second.Physical);
        m_PyramidBindlessByView.erase(pyramid);
    }
    if (shadowMap != m_ShadowMapByView.end())
    {
        if (shadowMap->second.Physical.IsValid() && !m_PoolOwnedShadowMapViews.contains(viewId))
            m_Device->DestroyTexture(shadowMap->second.Physical);
        m_ShadowMapByView.erase(shadowMap);
    }
    m_PoolOwnedShadowMapViews.erase(viewId);
    m_MsmMomentsByView.erase(viewId);
    m_SdsmRingRG.DestroyView(m_Device, viewId);
    for (const auto& rings : m_StaticLayerVerifyRings)
        if (rings)
            rings->DestroyView(m_Device, viewId);

    m_StaticCasterLayerByView.Erase(viewId);
    m_SkippedCullCascadeMaskByView.Erase(viewId);
    std::erase_if(m_TerrainShadows, [viewId](const PublishedTerrainShadow& entry) { return entry.View == viewId; });
    if (const auto cloud = std::ranges::find(m_CloudShadows, viewId, &PublishedCloudShadow::View);
        cloud != m_CloudShadows.end())
    {
        rs.Textures().InvalidateBindless(cloud->Map.Texture);
        m_CloudShadows.erase(cloud);
    }
    m_PointShadowDeclareState.erase(viewId);
    m_MinMaxPyramid.ReleaseView(viewId);
    m_CachedFrameData.erase(viewId);
    m_CascadeShadowCache.ReleaseView(viewId);
    m_CascadeContentFit.erase(viewId);
    m_TintContentFit.erase(viewId);
    m_MotionPlanByView.erase(viewId);
    m_MotionScheduler.ReleaseView(viewId);
    m_CascadeCacheLogCounter.erase(viewId);
    m_PrevSnappedHalfExtent.erase(viewId);
    m_TexelGridPhaseByView.Erase(viewId);
    m_SDSMBoundsByView.erase(viewId);
    m_ShadowReceiversByView.erase(viewId);
    m_ViewFits.erase(viewId);
    m_FrozenFits.erase(viewId);
}

const TerrainShadowMap* ShadowMapRenderFeature::FindTerrainShadowMap(ViewId viewId,
                                                                     uint64_t frameStamp) const
{
    for (const PublishedTerrainShadow& entry : m_TerrainShadows)
        if (entry.View == viewId)
            return entry.HasMap && entry.MapStamp == frameStamp ? &entry.Map : nullptr;
    return nullptr;
}

void ShadowMapRenderFeature::WriteTerrainShadowMap(ViewId viewId, RenderServices& rs,
                                                   uint64_t frameStamp, ShadowDataGPU& out) const
{
    const TerrainShadowMap* published = FindTerrainShadowMap(viewId, frameStamp);
    if (!published)
        return;
    const TerrainShadowMap& map = *published;
    // The receivers shade in the render-origin-relative frame (vPosRel), so the grid is rebased the
    // same way.
    const Rendering::CameraData cam = rs.Views().ResolveCameraData(viewId);
    const Mathematics::WorldPosition origin{
        static_cast<double>(cam.renderOriginSector[0]) * Mathematics::kWorldSectorSize,
        static_cast<double>(cam.renderOriginSector[1]) * Mathematics::kWorldSectorSize,
        static_cast<double>(cam.renderOriginSector[2]) * Mathematics::kWorldSectorSize};
    const TerrainShadowGrid grid = TerrainShadowGridOf(map, origin);
    out.terrainShadowGrid0 = grid.Grid0;
    out.terrainShadowGrid1 = grid.Grid1;
    out.terrainShadowGrid2 = grid.Grid2;
    out.terrainShadowGrid3 = grid.Grid3;
    out.terrainShadowSource[0] = map.MapBindlessIndex;
    out.terrainShadowSource[1] = map.GroundBindlessIndex;
    out.terrainShadowSource[2] = 1u;
    out.terrainShadowSource[3] = map.MapSide;
    out.terrainShadowField[0] = map.FieldLitBindlessIndex;
    out.terrainShadowField[1] = map.FieldLitLevels;
}

ShadowMapRenderFeature::TerrainShadowGrid ShadowMapRenderFeature::TerrainShadowGridOf(
    const TerrainShadowMap& map, const Mathematics::WorldPosition& origin)
{
    // The positions are rebased in double before the narrowing. The extent bounds "on the terrain";
    // the height span places the grid.
    const double centerX = map.TerrainX + 0.5 * static_cast<double>(map.HeightSpanX);
    const double centerZ = map.TerrainZ + 0.5 * static_cast<double>(map.HeightSpanZ);
    TerrainShadowGrid grid;
    grid.Grid0 = Mathematics::Vector4(static_cast<float>(centerX - origin.X), static_cast<float>(centerZ - origin.Z),
                                      static_cast<float>(map.TerrainX - origin.X),
                                      static_cast<float>(map.TerrainZ - origin.Z));
    grid.Grid1 = Mathematics::Vector4(map.ExtentX, map.ExtentZ, map.SunX, map.SunZ);
    grid.Grid2 = Mathematics::Vector4(map.TanElevation, map.Texel, map.UMin, map.VMin);
    grid.Grid3 = Mathematics::Vector4(map.SamplesU, map.SamplesV, static_cast<float>(map.BaseY - origin.Y), 0.0f);
    return grid;
}

Rendering::TextureHandle ShadowMapRenderFeature::GetShadowMapTexture(
    Rendering::ViewId viewId, const RenderGraph::RGFrame& frame) const
{
    auto it = m_ShadowMapByView.find(viewId);
    if (it == m_ShadowMapByView.end() || !it->second.AdoptedFor.IsFor(frame))
        return {};
    return it->second.Physical;
}

void ShadowMapRenderFeature::AdoptPooledShadowMap(Rendering::ViewId viewId,
                                                       Rendering::TextureHandle physical,
                                                       RenderServices& rs,
                                                       RenderGraph::RGFrame& frame)
{
    auto it = m_ShadowMapByView.find(viewId);
    if (it != m_ShadowMapByView.end() && it->second.Physical == physical)
    {
        // Same physical, new frame: refresh the stamp so the steady-state view
        // keeps serving this handle. Skipping this would expire the entry after
        // its first frame and silently drop every view's shadows.
        it->second.AdoptedFor.Stamp(frame);
        it->second.Resolution = m_Config.Resolution;
        return;
    }

    // The handle changed: drop what the old physical held. The pool owns both textures.
    // Keep this frame's cascade fit: it holds no handle, and the node caches it before
    // this adopt, so every cascade renders into the new physical on this frame.
    if (it != m_ShadowMapByView.end() && it->second.Physical.IsValid())
    {
        auto pcssIt = m_PcssBindlessByView.find(viewId);
        if (pcssIt != m_PcssBindlessByView.end())
        {
            // Release the OLD physical's bindless slots and the per-layer views
            // written into them. Dropping only our index map would park neither:
            // the slot would never be reissued and its descriptor would keep
            // pointing at a view of a texture the pool is about to free, and the
            // id-keyed bindless cache would hand the stale index straight back to
            // the re-registration below whenever the pool reissues the handle id.
            rs.Textures().InvalidateBindless(it->second.Physical);
            m_PcssBindlessByView.erase(pcssIt);
        }
        // Retained cascade layers died with the old physical; the static-cache
        // records must not skip against a fresh Undefined image. (The tint
        // array can realloc on the same config-change frames; clearing the
        // whole view covers both slot families.)
        ForgetRetainedCascadeContent(viewId);
    }

    if (physical.IsValid())
    {
        AdoptedShadowMap& adopted = m_ShadowMapByView[viewId];
        adopted.Physical = physical;
        adopted.AdoptedFor.Stamp(frame);
        adopted.Resolution = m_Config.Resolution;
        m_PoolOwnedShadowMapViews.insert(viewId);
    }
    else if (it != m_ShadowMapByView.end())
    {
        m_ShadowMapByView.erase(it);
        m_PoolOwnedShadowMapViews.erase(viewId);
    }
}

Rendering::TextureHandle ShadowMapRenderFeature::GetMsmMomentsTexture(Rendering::ViewId viewId,
                                                                      const RenderGraph::RGFrame& frame) const
{
    const auto it = m_MsmMomentsByView.find(viewId);
    if (it == m_MsmMomentsByView.end() || !it->second.AdoptedFor.IsFor(frame))
        return {};
    return it->second.Physical;
}

void ShadowMapRenderFeature::AdoptPooledMsmMoments(Rendering::ViewId viewId, Rendering::TextureHandle physical,
                                                   RenderGraph::RGFrame& frame)
{
    if (!physical.IsValid())
    {
        m_MsmMomentsByView.erase(viewId);
        return;
    }
    AdoptedShadowMap& adopted = m_MsmMomentsByView[viewId];
    adopted.Physical = physical;
    adopted.AdoptedFor.Stamp(frame);
    if (!m_MsmSampler.IsValid() && m_Device)
        m_MsmSampler = m_Device->CreateSampler(Rendering::SamplerDesc::MaterialLinearClamp("MsmMomentsLinearClamp"));
}

// MSM4 moments storage. UNORM16 is the quality-preferred encoding; core
// WebGPU has no 16-bit UNORM color formats, so those devices store moments as
// FLOAT16 (same channel count, sampled as float either way).
static Rendering::TextureFormat MsmMomentsFormat(const Rendering::IDevice& device)
{
    return device.GetCapabilities().supportsUnorm16TextureFormats
               ? Rendering::TextureFormat::R16G16B16A16_UNORM
               : Rendering::TextureFormat::R16G16B16A16_FLOAT;
}

Rendering::TextureHandle ShadowMapRenderFeature::GetMsmMomentsStubTexture()
{
    if (!m_Device)
        return m_MsmMomentsStub;

    // The stub at slot 10 needs the sampler too: the world-pass write skips an image without one.
    // AdoptPooledMsmMoments makes the sampler only for an adopted array, so a stub-only view makes it here.
    if (!m_MsmSampler.IsValid())
    {
        m_MsmSampler = m_Device->CreateSampler(
            Rendering::SamplerDesc::MaterialLinearClamp("MsmMomentsLinearClamp"));
    }

    if (m_MsmMomentsStub.IsValid())
        return m_MsmMomentsStub;

    // 1x1 moments-format array with NumCascades layers — minimum allocation
    // that satisfies a sampler2DArray descriptor binding for the world
    // pass while MSM4 isn't the active filter quality. The shader's
    // `if (quality == 4)` gate prevents any sampling, so the contents are
    // irrelevant. Total size is ~32 bytes per cascade × 4 = ~128 bytes.
    Rendering::TextureDesc td{};
    td.width = 1;
    td.height = 1;
    td.depth = 1;
    td.mipLevels = 1;
    td.arrayLayers = m_Config.NumCascades;
    td.format = static_cast<uint32_t>(MsmMomentsFormat(*m_Device));
    td.usage = static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource);
    td.sampleCount = 1;
    td.flags = Rendering::TextureCreateFlags::ForceArrayView;
    td.persistent = true;
    td.initialState = Rendering::ResourceState::ShaderResource;
    td.debugName = "MsmMoments.Stub";
    m_MsmMomentsStub = m_Device->CreateTexture(td);
    return m_MsmMomentsStub;
}

Rendering::TextureHandle ShadowMapRenderFeature::GetMsmMomentsTextureForBinding(
    Rendering::ViewId viewId, const RenderGraph::RGFrame& frame)
{
    auto live = GetMsmMomentsTexture(viewId, frame);
    if (live.IsValid())
        return live;
    return GetMsmMomentsStubTexture();
}

Rendering::TextureDesc ShadowMapRenderFeature::MsmMomentsDesc() const
{
    Rendering::TextureDesc td{};
    td.width = m_Config.MomentsResolution;
    td.height = m_Config.MomentsResolution;
    td.depth = 1;
    td.mipLevels = 1;
    td.arrayLayers = m_Config.NumCascades;
    td.format = static_cast<uint32_t>(MsmMomentsFormat(*m_Device));
    // RenderTarget kept for backwards compatibility with the graphics
    // msm_write/blur path; UnorderedAccess required for the fused
    // msm_cascade compute dispatch's imageStore writes; ShaderResource
    // for the lighting-pass sampling at binding 10.
    td.usage = static_cast<uint32_t>(Rendering::TextureUsage::RenderTarget)
             | static_cast<uint32_t>(Rendering::TextureUsage::UnorderedAccess)
             | static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource);
    td.sampleCount = 1;
    td.flags = Rendering::TextureCreateFlags::ForceArrayView;
    return td;
}

void ShadowMapRenderFeature::CacheFrameData(Rendering::ViewId viewId, const CascadeFrameData& data)
{
    // A cascade that the view stops drawing keeps old content in its layer. When the count changes, the first
    // frame of the new count draws every cascade, and no cascade defers against content of the old layout.
    const auto it = m_CachedFrameData.find(viewId);
    if (it != m_CachedFrameData.end() && it->second.NumCascades != data.NumCascades)
        ForgetRetainedCascadeContent(viewId);
    m_CachedFrameData[viewId] = data;
}

void ShadowMapRenderFeature::ForgetRetainedCascadeContent(Rendering::ViewId viewId)
{
    // The cache records go: the next render of each slot is FirstRender, a correctness class that never defers.
    m_CascadeShadowCache.InvalidateView(viewId);
    // The content fits and the motion plan reset in place, so a count change in the frame loop allocates nothing.
    // Every reader takes a fit that is not Valid, or a plan of another frame stamp, as absent.
    if (const auto it = m_CascadeContentFit.find(viewId); it != m_CascadeContentFit.end())
        it->second = {};
    if (const auto it = m_TintContentFit.find(viewId); it != m_TintContentFit.end())
        it->second = {};
    if (const auto it = m_MotionPlanByView.find(viewId); it != m_MotionPlanByView.end())
        it->second = MotionFramePlan{};
}

const CascadeFrameData* ShadowMapRenderFeature::GetCachedFrameData(Rendering::ViewId viewId) const
{
    auto it = m_CachedFrameData.find(viewId);
    return (it != m_CachedFrameData.end()) ? &it->second : nullptr;
}

void ShadowMapRenderFeature::SetKeepStaticCasterLayersForTests(bool enabled)
{
    if (enabled == m_KeepStaticCasterLayers)
        return;
    m_KeepStaticCasterLayers = enabled;
    // The change can come between a frame's slice registration and its declares. No layer kept before it
    // is restored, and the next capture waits for a later frame.
    m_CascadeShadowCache.DropStaticLayers(CascadeCacheDirtyCause::ConfigChanged);
}

bool ShadowMapRenderFeature::KeepsStaticCasterLayers() const
{
    return m_KeepStaticCasterLayers && m_DeviceKeepsStaticCasterLayers &&
           m_Config.Resolution <= kMaxStaticCasterLayerResolution;
}

bool ShadowMapRenderFeature::ViewKeepsStaticCasterLayer(const Rendering::ViewDesc& view) const
{
    return KeepsStaticCasterLayers() && view.purpose != Rendering::ViewPurpose::UtilityCapture &&
           view.participation != Rendering::ViewParticipation::OnDemand;
}

Rendering::TextureDesc ShadowMapRenderFeature::CascadeLayersDesc(uint32_t layers) const
{
    Rendering::TextureDesc desc{};
    desc.width = m_Config.Resolution;
    desc.height = m_Config.Resolution;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = layers;
    desc.format = static_cast<uint32_t>(kCascadeDepthFormat);
    desc.sampleCount = 1;
    return desc;
}

uint64_t ShadowMapRenderFeature::SunShadowMapBytesPerView() const
{
    const Rendering::TextureDesc desc = CascadeLayersDesc(m_Config.NumCascades);
    const uint64_t arrayBytes = static_cast<uint64_t>(desc.width) * desc.height * desc.arrayLayers *
                                Rendering::BytesPerPixel(static_cast<Rendering::TextureFormat>(desc.format));
    return KeepsStaticCasterLayers() ? 2u * arrayBytes : arrayBytes;
}

namespace
{
// What the error names, and what the view does without it.
struct NotAllocatedText
{
    const char* Texture;
    const char* Consequence;
};

NotAllocatedText NotAllocatedTextFor(ShadowMapRenderFeature::SunShadowTexture texture)
{
    using Texture = ShadowMapRenderFeature::SunShadowTexture;
    switch (texture)
    {
        case Texture::StillCasterCopy:
            return {"the copy of still shadow casters", "each cascade of that view draws all its casters again"};
        case Texture::SeeThroughTint:
            return {"the color map of see-through shadow casters", "their shadows in that view have no color"};
        case Texture::MinMaxPyramid:
            return {"the depth pyramid of the soft shadow filter", "the filter of that view runs without it"};
        case Texture::CascadeArray: break;
    }
    return {"the sun's shadow map", "that view draws no sun shadow"};
}
} // namespace

void ShadowMapRenderFeature::ReportSunShadowTextureNotAllocated(Rendering::ViewId viewId, SunShadowTexture texture,
                                                                uint32_t resolution, uint64_t bytes)
{
    using Settings = Rendering::DirectionalShadowProjectSettings;
    uint32_t& reported = m_NotAllocatedReportedResolution[static_cast<std::size_t>(texture)];
    if (reported == resolution)
        return;
    reported = resolution;

    uint32_t smallerStep = 0;
    for (const uint32_t step : Settings::kResolutionSteps)
        if (step < resolution)
            smallerStep = step;
    // The pool asks the device for a refused texture again in each frame, so it comes back once there is memory.
    const std::string fix =
        smallerStep != 0
            ? std::format("Set Shadow Resolution to {} in {}.", smallerStep, Settings::kSettingsPath)
            : std::string("Close other programs that use GPU memory. The shadow then comes back by itself.");
    const NotAllocatedText text = NotAllocatedTextFor(texture);
    constexpr uint64_t kBytesPerMiB = 1024ull * 1024ull;
    Logger::Log::Error("Shadows: the GPU did not allocate {} of view {} ({} MiB, at a Shadow Resolution of {}), so {}. {}",
                       text.Texture, static_cast<uint32_t>(viewId), bytes / kBytesPerMiB, resolution, text.Consequence,
                       fix);
}

bool ShadowMapRenderFeature::KeepsStaticCasterLayer(const Rendering::ViewDesc& view, uint32_t cascadeIndex) const
{
    if (!ViewKeepsStaticCasterLayer(view))
        return false;
    const CascadeFrameData* frameData = GetCachedFrameData(view.id);
    return frameData && cascadeIndex < frameData->NumCascades;
}

bool ShadowMapRenderFeature::NeedsCasterClassRanges(const Rendering::ViewDesc& view, uint32_t cascadeIndex) const
{
    return KeepsStaticCasterLayer(view, cascadeIndex) &&
           m_CascadeShadowCache.MayUseStaticLayer(static_cast<uint32_t>(view.id),
                                                  CascadeShadowCache::kDepthSlotBase + cascadeIndex);
}

const ShadowMapRenderFeature::PcssBindlessIndices*
ShadowMapRenderFeature::EnsurePcssBindlessTextures(
    Rendering::ViewId viewId, RenderServices& rs, const RenderGraph::RGFrame& frame)
{
    if (!rs.Textures().IsBindlessEnabled())
        return nullptr;

    // Liveness FIRST, above the cache hit: the cached indices name single-layer
    // views OF the adopted physical, so a handle that is not servable for THIS
    // frame invalidates a cache hit exactly as much as it blocks a fresh
    // registration. Checking only at the registration below would hand the
    // shader stale bindless slots on precisely the frames the guard exists for.
    auto shadowTex = GetShadowMapTexture(viewId, frame);
    if (!shadowTex.IsValid())
        return nullptr;

    auto it = m_PcssBindlessByView.find(viewId);
    if (it != m_PcssBindlessByView.end())
        return &it->second;

    // Register each cascade layer as a separate bindless Texture2D. The shadow map is
    // a 2D array texture, so each slot needs its own single-layer View2D — binding the
    // full array handle into a sampler2D slot yields undefined behavior on MoltenVK
    // (and likely other drivers), producing wrong/zero depth reads. arraySlice + a
    // non-Color aspect make TextureService create exactly that view and own it
    // alongside the slot; aspect=Depth is required so the blocker-search sampler2D
    // path reads the depth aspect (not Color) of the D32_FLOAT shadow texture. The
    // bindless allocator does NOT guarantee contiguous indices, so each cascade's
    // index is stored independently rather than computing as base+cascadeIdx.
    PcssBindlessIndices entry{};
    for (uint32_t c = 0; c < m_Config.NumCascades; ++c)
    {
        Rendering::BindlessTextureDesc desc{};
        desc.textureHandle = shadowTex;
        desc.type = Rendering::BindlessResourceType::Texture2D;
        desc.arraySlice = c;
        desc.aspect = Rendering::TextureAspect::Depth;
        desc.debugName = "ShadowCascadeRaw";
        uint32_t idx = rs.Textures().GetBindlessIndex(desc);
        if (idx == 0u)
            return nullptr;
        entry.Indices[c] = idx;
    }

    auto [insIt, inserted] = m_PcssBindlessByView.emplace(viewId, entry);
    return &insIt->second;
}

const ShadowMapRenderFeature::PcssBindlessIndices*
ShadowMapRenderFeature::GetPcssBindlessIndices(Rendering::ViewId viewId) const
{
    auto it = m_PcssBindlessByView.find(viewId);
    return (it != m_PcssBindlessByView.end()) ? &it->second : nullptr;
}

const ShadowMapRenderFeature::PyramidBindlessIndices*
ShadowMapRenderFeature::EnsurePyramidBindlessTextures(
    Rendering::ViewId viewId, RenderServices& rs,
    const ShadowMinMaxPyramid::FrameState& pyramid)
{
    if (!rs.Textures().IsBindlessEnabled())
        return nullptr;

    // Release BEFORE the liveness bail, so the slots are also dropped on the
    // frames where the pyramid stopped existing rather than merely moved.
    // Dropping the index map alone would park nothing: the slot would never be
    // reissued, its descriptor would keep pointing at a view of an image the
    // pool is about to free, and the id-keyed bindless cache would hand the
    // stale index straight back to the re-registration below whenever the pool
    // reissues the handle id.
    auto it = m_PyramidBindlessByView.find(viewId);
    if (it != m_PyramidBindlessByView.end() && it->second.Physical != pyramid.Physical)
    {
        rs.Textures().InvalidateBindless(it->second.Physical);
        m_PyramidBindlessByView.erase(it);
        it = m_PyramidBindlessByView.end();
    }

    if (!pyramid.Physical.IsValid() || pyramid.Levels <= 0 || pyramid.Layers == 0u)
        return nullptr;

    if (it != m_PyramidBindlessByView.end())
        return &it->second;

    // One Texture2D per cascade layer, spanning EVERY mip level. mipCount = 0 is
    // "all remaining": the early-out picks a level by penumbra radius and reads
    // it with texelFetch(.., lod), which a single-level view cannot serve. The
    // loop covers the texture's array layers, so a later frame that draws more
    // cascades into the same texture finds each index. A view built past the
    // last layer fails to create and would silently fall back to the whole-array view.
    PyramidBindlessIndices entry{};
    entry.Physical = pyramid.Physical;
    for (uint32_t c = 0; c < pyramid.ArrayLayers && c < kMaxShadowCascades; ++c)
    {
        Rendering::BindlessTextureDesc desc{};
        desc.textureHandle = pyramid.Physical;
        desc.type = Rendering::BindlessResourceType::Texture2D;
        desc.mipCount = 0;
        desc.arraySlice = c;
        desc.debugName = "ShadowMinMaxPyramid";
        const uint32_t idx = rs.Textures().GetBindlessIndex(desc);
        if (idx == 0u)
            return nullptr;
        entry.Indices[c] = idx;
    }

    auto [insIt, inserted] = m_PyramidBindlessByView.emplace(viewId, entry);
    return &insIt->second;
}

bool ShadowMapRenderFeature::AABBsIntersect(
    const Mathematics::Vector3& aMin,
    const Mathematics::Vector3& aMax,
    const Mathematics::Vector3& bMin,
    const Mathematics::Vector3& bMax)
{
    return aMin.x <= bMax.x && aMax.x >= bMin.x
        && aMin.y <= bMax.y && aMax.y >= bMin.y
        && aMin.z <= bMax.z && aMax.z >= bMin.z;
}

void ShadowMapRenderFeature::ComputeExtendedSliceCornersWS(
    const Matrix4x4& cameraViewProj, float nearPlane, float farPlane,
    float sliceNearDist, float sliceFarDist, Vector3 outCorners[8])
{
    const Matrix4x4 invViewProj = Mathematics::Inverse(cameraViewProj);
    Vector3 fullCorners[8];
    ExtractFrustumCornersWS(invViewProj, fullCorners);

    // Mirror ComputeCascades' slice interpolation, without its earlier start for
    // a long blend band. Fractions are normalized against the full camera range;
    // cascade 0's near fraction collapses to 0 when the caller passes nearPlane
    // as sliceNearDist.
    const float frustumRange = std::max(farPlane - nearPlane, 1e-4f);
    float cascadeNear = (sliceNearDist - nearPlane) / frustumRange;
    float cascadeFar = (sliceFarDist - nearPlane) / frustumRange;

    const float sliceFrac = cascadeFar - cascadeNear;
    const float overlap = sliceFrac * kCascadeOverlapFraction;
    cascadeNear = std::max(0.0f, cascadeNear - overlap);
    cascadeFar = std::min(1.0f, cascadeFar + overlap);

    for (int i = 0; i < 4; ++i)
    {
        const Vector3 nearPt = fullCorners[i];
        const Vector3 farPt = fullCorners[i + 4];
        const Vector3 delta = farPt - nearPt;
        outCorners[i] = nearPt + delta * cascadeNear;
        outCorners[i + 4] = nearPt + delta * cascadeFar;
    }
}

void ShadowMapRenderFeature::BuildCascadeCasterCullPlanes(
    const Matrix4x4& lightVP, Vector4 outPlanes[6])
{
    Rendering::ExtractFrustumPlanes(lightVP, outPlanes);
    // Retire the near plane (index 4 — reverse-Z near is row3 - row2). Mirror of
    // the degenerate plane used to kill a cascade outright: w = -1e38f makes every
    // sphere test fail, so w = +1e38f makes every sphere test pass. The unit
    // normal is kept so any downstream renormalization is a no-op.
    //
    // See the header for why a directional cascade's near plane must not gate the
    // caster set, and why DepthClampEnable on the depth pass is the other half.
    constexpr float kAlwaysPassW = 1.0e38f;
    outPlanes[4] = Vector4{1.0f, 0.0f, 0.0f, kAlwaysPassW};
}

void ShadowMapRenderFeature::TightenCascadeSidePlanes(const Matrix4x4& lightVP,
                                                      const Vector4& footprintNdc,
                                                      float orthoHalfExtent, float slackWorld,
                                                      Vector4 planes[6])
{
    // Under an orthographic light, NDC.xy is an affine function of light-space
    // XY and independent of depth, so the footprint bounds the receivers it was
    // built from at every depth — the zero-false-cull core (correctness F9c).
    float xMin = footprintNdc.x;
    float yMin = footprintNdc.y;
    float xMax = footprintNdc.z;
    float yMax = footprintNdc.w;

    // Inflate by the world-space slack (NDC ±1 spans ±orthoHalfExtent world
    // units on both axes for the square ortho), then intersect with the
    // existing ortho extent so the tightened planes are never looser than the
    // original [-1, 1] side planes (can only cull more, never break near/far).
    if (!(orthoHalfExtent > kMinCullHalfExtent))
        return;
    const float slackNdc = slackWorld / orthoHalfExtent;
    xMin = std::max(-1.0f, xMin - slackNdc); xMax = std::min(1.0f, xMax + slackNdc);
    yMin = std::max(-1.0f, yMin - slackNdc); yMax = std::min(1.0f, yMax + slackNdc);
    if (xMin >= xMax || yMin >= yMax)
        return; // collapsed footprint — keep the full frustum (never over-cull).

    // Rebuild the four side planes from the VP rows at the footprint bounds,
    // generalizing ExtractFrustumPlanes' (row3 ± row{0,1}) for the [-1, 1] box
    // to arbitrary [xMin, xMax] x [yMin, yMax]:
    //   left   (ndc.x >= xMin): row0 - xMin*row3
    //   right  (ndc.x <= xMax): xMax*row3 - row0
    //   bottom (ndc.y >= yMin): row1 - yMin*row3
    //   top    (ndc.y <= yMax): yMax*row3 - row1
    const glm::mat4& m = lightVP.GetGLM();
    const glm::vec4 r0 = glm::row(m, 0);
    const glm::vec4 r1 = glm::row(m, 1);
    const glm::vec4 r3 = glm::row(m, 3);
    auto storeNormalized = [&planes](int idx, const glm::vec4& v)
    {
        const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
        const float inv = len > 0.0f ? 1.0f / len : 1.0f;
        planes[idx] = Vector4(v.x * inv, v.y * inv, v.z * inv, v.w * inv);
    };
    storeNormalized(0, r0 - xMin * r3);
    storeNormalized(1, xMax * r3 - r0);
    storeNormalized(2, r1 - yMin * r3);
    storeNormalized(3, yMax * r3 - r1);
    // planes[4] (near) and planes[5] (far) are left as extracted — the depth
    // extent and the light back-extension are unchanged.
}

void ShadowMapRenderFeature::ComposeCascadeCasterCullPlanes(const CascadeFrameData& frame, uint32_t c,
                                                            bool outlineCulls, bool footprintCulls,
                                                            float freezeDriftWorld, Vector4 planes[6])
{
    BuildCascadeCasterCullPlanes(frame.LightVPRel[c], planes);
    // The outline is cut to the footprint already. It takes the side planes and the retired near plane's slot.
    if (outlineCulls && frame.CasterOutline[c].EdgeCount != 0)
    {
        WriteCascadeCasterOutlinePlanes(frame.CasterOutline[c], frame.LightVPRel[c], planes);
        return;
    }
    if (footprintCulls && frame.CasterFootprintApplies[c])
        TightenCascadeSidePlanes(frame.LightVPRel[c], frame.CasterFootprint[c], frame.OrthoHalfExtent[c],
                                 freezeDriftWorld, planes);
}

void ShadowMapRenderFeature::ComposeScheduledCasterCullPlanes(const CascadeFrameData& frame, uint32_t c,
                                                              bool outlineCulls, bool fitFreeze, Vector4 planes[6])
{
    // The footprint's slack covers the drift the fit freeze allows.
    const float freezeDrift = fitFreeze ? kFreezeFootprintDriftFraction * frame.OrthoHalfExtent[c] : 0.0f;
    ComposeCascadeCasterCullPlanes(frame, c, outlineCulls, IsCasterReductionEnabled(), freezeDrift, planes);
}

void ShadowMapRenderFeature::SetShowThumbnails(bool show)
{
    // A cascade drawn under its reader outline holds only the casters that its readers sample. The thumbnails show
    // the whole map, so every cascade draws again, with the outline off.
    if (show && !m_ShowThumbnails)
    {
        for (const auto& [viewId, fit] : m_ViewFits)
            m_CascadeShadowCache.InvalidateView(static_cast<uint32_t>(viewId));
    }
    m_ShowThumbnails = show;
}

namespace
{

// Returns true when the slice overlaps sceneBoundsRel in both world space and 3D light space.
bool SliceOverlapsSceneBounds(const Matrix4x4& lightRot,
                              const Vector3 cornersRel[8],
                              const ShadowMapRenderFeature::SceneBoundsRel* sceneBoundsRel)
{
    if (sceneBoundsRel == nullptr ||
        sceneBoundsRel->Min.x > sceneBoundsRel->Max.x ||
        sceneBoundsRel->Min.y > sceneBoundsRel->Max.y ||
        sceneBoundsRel->Min.z > sceneBoundsRel->Max.z)
    {
        return false;
    }

    Vector3 sliceMinWorld = cornersRel[0];
    Vector3 sliceMaxWorld = cornersRel[0];
    for (int cornerIndex = 1; cornerIndex < 8; ++cornerIndex)
    {
        const Vector3& corner = cornersRel[cornerIndex];
        sliceMinWorld.x = std::min(sliceMinWorld.x, corner.x);
        sliceMinWorld.y = std::min(sliceMinWorld.y, corner.y);
        sliceMinWorld.z = std::min(sliceMinWorld.z, corner.z);
        sliceMaxWorld.x = std::max(sliceMaxWorld.x, corner.x);
        sliceMaxWorld.y = std::max(sliceMaxWorld.y, corner.y);
        sliceMaxWorld.z = std::max(sliceMaxWorld.z, corner.z);
    }
    if (!ShadowMapRenderFeature::AABBsIntersect(sliceMinWorld, sliceMaxWorld, sceneBoundsRel->Min,
                                                sceneBoundsRel->Max))
    {
        return false;
    }

    Vector3 sliceMinLS{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                       std::numeric_limits<float>::max()};
    Vector3 sliceMaxLS{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
                       std::numeric_limits<float>::lowest()};
    Vector3 sceneMinLS = sliceMinLS;
    Vector3 sceneMaxLS = sliceMaxLS;
    for (int cornerIndex = 0; cornerIndex < 8; ++cornerIndex)
    {
        const Vector3& sliceCorner = cornersRel[cornerIndex];
        const Vector4 sliceLS = lightRot.Transform(Vector4{sliceCorner.x, sliceCorner.y, sliceCorner.z, 1.0f});
        sliceMinLS.x = std::min(sliceMinLS.x, sliceLS.x);
        sliceMaxLS.x = std::max(sliceMaxLS.x, sliceLS.x);
        sliceMinLS.y = std::min(sliceMinLS.y, sliceLS.y);
        sliceMaxLS.y = std::max(sliceMaxLS.y, sliceLS.y);
        sliceMinLS.z = std::min(sliceMinLS.z, sliceLS.z);
        sliceMaxLS.z = std::max(sliceMaxLS.z, sliceLS.z);

        const Vector3 sceneCorner{
            (cornerIndex & 1) ? sceneBoundsRel->Max.x : sceneBoundsRel->Min.x,
            (cornerIndex & 2) ? sceneBoundsRel->Max.y : sceneBoundsRel->Min.y,
            (cornerIndex & 4) ? sceneBoundsRel->Max.z : sceneBoundsRel->Min.z};
        const Vector4 sceneLS = lightRot.Transform(Vector4{sceneCorner.x, sceneCorner.y, sceneCorner.z, 1.0f});
        sceneMinLS.x = std::min(sceneMinLS.x, sceneLS.x);
        sceneMaxLS.x = std::max(sceneMaxLS.x, sceneLS.x);
        sceneMinLS.y = std::min(sceneMinLS.y, sceneLS.y);
        sceneMaxLS.y = std::max(sceneMaxLS.y, sceneLS.y);
        sceneMinLS.z = std::min(sceneMinLS.z, sceneLS.z);
        sceneMaxLS.z = std::max(sceneMaxLS.z, sceneLS.z);
    }

    // Full 3D light-space overlap keeps upstream-only and downstream-only boxes from clamping slice corners.
    return ShadowMapRenderFeature::AABBsIntersect(sliceMinLS, sliceMaxLS, sceneMinLS, sceneMaxLS);
}

} // namespace

void ShadowMapRenderFeature::ComputeClampedLightSpaceSphere(
    const Matrix4x4& lightRot, const Vector3 cornersRel[8], const SceneBoundsRel* sceneBoundsRel,
    float& outRadius, float& outCenterXLS, float& outCenterYLS)
{
    const bool clamp = SliceOverlapsSceneBounds(lightRot, cornersRel, sceneBoundsRel);

    Vector3 ls[8];
    Vector3 centre{0.0f, 0.0f, 0.0f};
    for (int i = 0; i < 8; ++i)
    {
        Vector3 c = cornersRel[i];
        if (clamp)
        {
            c.x = std::clamp(c.x, sceneBoundsRel->Min.x, sceneBoundsRel->Max.x);
            c.y = std::clamp(c.y, sceneBoundsRel->Min.y, sceneBoundsRel->Max.y);
            c.z = std::clamp(c.z, sceneBoundsRel->Min.z, sceneBoundsRel->Max.z);
        }
        const Vector4 p = lightRot.Transform(Vector4{c.x, c.y, c.z, 1.0f});
        ls[i] = Vector3{p.x, p.y, p.z};
        centre = Vector3{centre.x + p.x, centre.y + p.y, centre.z + p.z};
    }
    centre = Vector3{centre.x * 0.125f, centre.y * 0.125f, centre.z * 0.125f};

    // FULL 3D radius, deliberately — not the radius of the XY projection.
    //
    // Only the 3D radius is rotation-invariant. The corner set is rigid, so
    // distances within it are fixed no matter where the camera looks. The XY
    // projection of that set is NOT: projecting a rotating 3D offset onto the
    // light's fixed XY plane changes its length, which is the same reason a
    // light-space AABB breathes. Using a 3D radius to bound a 2D extent is what
    // the invariance costs — measured at ~19% coarser texels than the mean AABB,
    // ~9% against the AABB's own worst case after the band snap rounds up.
    float r2 = 0.0f;
    for (const Vector3& p : ls)
    {
        const float dx = p.x - centre.x;
        const float dy = p.y - centre.y;
        const float dz = p.z - centre.z;
        r2 = std::max(r2, dx * dx + dy * dy + dz * dz);
    }
    if (clamp && r2 <= 0.0f)
    {
        ComputeClampedLightSpaceSphere(lightRot, cornersRel, nullptr, outRadius, outCenterXLS, outCenterYLS);
        return;
    }
    outRadius = std::sqrt(r2);
    outCenterXLS = centre.x;
    outCenterYLS = centre.y;
}

void ShadowMapRenderFeature::ComputeClampedLightSpaceBounds(
    const Matrix4x4& lightRot, const Vector3 cornersRel[8], const SceneBoundsRel* sceneBoundsRel,
    Vector3& outMinLS, Vector3& outMaxLS)
{
    // A degenerate or disjoint scene box skips clamping so empty slices never snap onto distant casters.
    const bool clamp = SliceOverlapsSceneBounds(lightRot, cornersRel, sceneBoundsRel);

    outMinLS = Vector3{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                       std::numeric_limits<float>::max()};
    outMaxLS = Vector3{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
                       std::numeric_limits<float>::lowest()};

    for (int i = 0; i < 8; ++i)
    {
        Vector3 c = cornersRel[i];
        if (clamp)
        {
            // Clamp in WORLD space, before the light rotation. The constraint
            // being expressed is "the slice reaches below the ground", which is
            // a world-axis fact; after projection onto the light direction the
            // scene's lateral span swamps it and the intersection is a no-op.
            c.x = std::clamp(c.x, sceneBoundsRel->Min.x, sceneBoundsRel->Max.x);
            c.y = std::clamp(c.y, sceneBoundsRel->Min.y, sceneBoundsRel->Max.y);
            c.z = std::clamp(c.z, sceneBoundsRel->Min.z, sceneBoundsRel->Max.z);
        }
        const Vector4 ls = lightRot.Transform(Vector4{c.x, c.y, c.z, 1.0f});
        outMinLS.x = std::min(outMinLS.x, ls.x); outMaxLS.x = std::max(outMaxLS.x, ls.x);
        outMinLS.y = std::min(outMinLS.y, ls.y); outMaxLS.y = std::max(outMaxLS.y, ls.y);
        outMinLS.z = std::min(outMinLS.z, ls.z); outMaxLS.z = std::max(outMaxLS.z, ls.z);
    }
    if (clamp && std::max(outMaxLS.x - outMinLS.x, outMaxLS.y - outMinLS.y) <= 0.0f)
        ComputeClampedLightSpaceBounds(lightRot, cornersRel, nullptr, outMinLS, outMaxLS);
}

bool ShadowMapRenderFeature::IsCascadeCullSkipped(Rendering::ViewId viewId,
                                                  uint32_t cascadeIndex) const
{
    if (cascadeIndex >= kMaxShadowCascades)
        return false;
    const uint8_t* mask = m_SkippedCullCascadeMaskByView.Find(viewId);
    return mask != nullptr && ((*mask & static_cast<uint8_t>(1u << cascadeIndex)) != 0u);
}

bool ShadowMapRenderFeature::ShouldSkipCachedCascadeCull(
    const CascadeShadowCache& cache, Rendering::ViewId viewId, uint32_t cascadeIndex,
    const CascadeRenderInputs& depthIn, DepthUnderDrawKind pendingUnderDraw,
    bool cacheEnabled, bool verifyStaticLayers, bool hasRecentPhysical,
    bool hasTransmissiveCasters)
{
    if (!cacheEnabled || verifyStaticLayers || !hasRecentPhysical || hasTransmissiveCasters ||
        cascadeIndex >= kMaxShadowCascades)
        return false;
    return cache.PeekCause(viewId, CascadeShadowCache::kDepthSlotBase + cascadeIndex, depthIn,
                           pendingUnderDraw) == CascadeCacheDirtyCause::Cached;
}

void ShadowMapRenderFeature::OnScheduleCulling(const FeatureCullingContext& ctx)
{
    m_SkippedCullCascadeMaskByView.Clear();
    if (ctx.CullingPipeline == nullptr || ctx.Views == nullptr || ctx.Cameras == nullptr)
        return;
    const bool forceCullThisFrame = m_RequireCullNextFrame;
    m_RequireCullNextFrame = false;

    const bool outlineCulls = CasterOutlineCulls();

    auto findCamera = [ctx](Rendering::CameraId id) -> const Rendering::CameraInfo*
    {
        for (const Rendering::CameraInfo& cam : *ctx.Cameras)
        {
            if (cam.id == id)
                return &cam;
        }
        return nullptr;
    };

    for (const Rendering::ViewDesc& view : *ctx.Views)
    {
        // The same gate as the per-view culling loop: a lapsed OnDemand view or a
        // paused view dispatches no cascade culling.
        if (!view.DrawsWorld())
            continue;

        const Rendering::CameraInfo* camInfo = findCamera(view.cameraId);
        if (camInfo == nullptr)
            continue;
        const Rendering::CameraData* camData = &camInfo->data;

        // This frame's fit, computed here so the casters are culled to the
        // same fit the cascades rasterize with (the ShadowMap node declares
        // from it). Without services, the last declared fit.
        const CascadeFrameData* frameData = ctx.Services
                                                ? FitViewCascadesForCulling(*ctx.Services, view, *camData)
                                                : GetCachedFrameData(view.id);
        if (frameData == nullptr || frameData->NumCascades == 0)
            continue;

        const Rendering::CameraDerivedData camera = Rendering::DeriveCameraData(*camData, camInfo->ranges);

        // One SubmitCascadeGroup per shadow view: the kViewCount=NumCascades
        // PSO variant fans the candidate range into all cascade slices in
        // one dispatch.
        Rendering::CascadeCullingGroup group{};
        group.viewId          = view.id;
        group.cascadeCount    = std::min<uint32_t>(frameData->NumCascades,
                                                   Rendering::kMaxCullingViewsPerDispatch);
        group.cameraForward   = camera.Forward;
        // The caster planes come from LightVPRel, relative to the origin of the fit's sector; the
        // kernel composes each caster center against that sector, so both stay small at any distance.
        group.originSector = frameData->RenderOriginSector;
        group.nearPlane       = camera.NearPlane;
        group.farPlane        = camera.FarPlane;
        group.firstInstance   = 0;
        group.instanceCount   = ctx.InstanceCount;
        group.renderLayerMask = view.ActiveRenderLayerMask();
        group.dropEditorHidden = view.DropsEditorHidden();
        group.frameIndex      = ctx.FrameIndex;
        group.deltaTime       = ctx.DeltaTime;

        // Degenerate plane: any sphere test of the form
        //   dot(center, normal) + w < -radius
        // is trivially true for w = -1e38f, so SphereOutsideFrustum returns true
        // on the very first plane and the cascade culls every instance.
        constexpr float kDegenerateW = -1.0e38f;
        const Mathematics::Vector4 kDegeneratePlane{1.0f, 0.0f, 0.0f, kDegenerateW};

        const bool cacheEnabled = IsStaticShadowCacheEnabled();
        const uint32_t shadowResolution = GetConfig().Resolution;
        uint64_t adoptedPhysical = 0u;
        bool hasRecentPhysical = false;
        bool hasTransmissiveCasters = false;
        bool hasContributorCommands = false;
        if (ctx.Services != nullptr && m_Initialized && cacheEnabled && !m_VerifyStaticCasterLayers &&
            !forceCullThisFrame && ctx.Frame != nullptr)
        {
            if (const auto adoptedIt = m_ShadowMapByView.find(view.id);
                adoptedIt != m_ShadowMapByView.end() && adoptedIt->second.Physical.IsValid() &&
                adoptedIt->second.Resolution == shadowResolution &&
                adoptedIt->second.AdoptedFor.Frame == ctx.Frame &&
                ctx.Frame->FrameIndex() >= adoptedIt->second.AdoptedFor.FrameIndex &&
                (ctx.Frame->FrameIndex() - adoptedIt->second.AdoptedFor.FrameIndex) <= 1u)
            {
                adoptedPhysical = static_cast<uint64_t>(adoptedIt->second.Physical);
                hasRecentPhysical = true;
            }
            hasTransmissiveCasters = ctx.Services->HasTransmissiveCasterInView(view.id);
            hasContributorCommands = ctx.Services->HasDepthCommands(view.id, DepthPassType::ShadowCascade);
        }

        uint8_t skippedCachedMask = 0u;
        bool anyLiveCascade = false;
        for (uint32_t c = 0; c < group.cascadeCount; ++c)
        {
            bool cascadeLive = true;

            if (hasRecentPhysical && !hasTransmissiveCasters && ctx.Services != nullptr)
            {
                const uint32_t slot = CascadeShadowCache::kDepthSlotBase + c;
                const CascadeRenderInputs depthIn = BuildCascadeCacheInputs(
                    *ctx.Services, view.id, *frameData, c, adoptedPhysical, shadowResolution,
                    hasContributorCommands, m_FitFreezeEnabled, outlineCulls, m_CascadeShadowCache, slot);
                const DepthUnderDrawKind pendingUnderDraw = ctx.Services->DepthUnderDraw().Peek(
                    static_cast<uint32_t>(view.id), static_cast<uint8_t>(DepthPassType::ShadowCascade), c);
                if (ShouldSkipCachedCascadeCull(m_CascadeShadowCache, view.id, c, depthIn, pendingUnderDraw,
                                                cacheEnabled, m_VerifyStaticCasterLayers, hasRecentPhysical,
                                                hasTransmissiveCasters))
                {
                    cascadeLive = false;
                    skippedCachedMask |= static_cast<uint8_t>(1u << c);
                }
            }

            group.lightVP[c] = frameData->LightVPRel[c];

            if (cascadeLive)
            {
                // The casters inside the cascade's reader outline, or inside its caster footprint
                // (CascadeFrameData::CasterFootprint): both are in light NDC, so they apply to LightVPRel as it is.
                // Far (plane 5) is the fit's own.
                Mathematics::Vector4 planes[6]{};
                ComposeScheduledCasterCullPlanes(*frameData, c, outlineCulls, m_FitFreezeEnabled, planes);

                for (int p = 0; p < 6; ++p)
                    group.frustumPlanes[c][p] = planes[p];
                anyLiveCascade = true;
            }
            else
            {
                for (int p = 0; p < 6; ++p)
                    group.frustumPlanes[c][p] = kDegeneratePlane;
            }
        }

        if (skippedCachedMask != 0u)
            m_SkippedCullCascadeMaskByView.GetOrInsert(view.id) = skippedCachedMask;

        // If every cascade is Cached, skip the group dispatch entirely.
        if (!anyLiveCascade)
            continue;

        ctx.CullingPipeline->SubmitCascadeGroup(group);
    }
}

} // namespace Engine::Renderer
} // namespace GameEngine
