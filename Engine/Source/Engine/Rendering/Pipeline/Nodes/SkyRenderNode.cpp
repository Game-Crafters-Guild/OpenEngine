#include "Engine/Rendering/Pipeline/Nodes/SkyRenderNode.h"
#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "Core/Time.h"
#include "Engine/Rendering/HeightFogParamsUBO.h"
#include "Engine/Rendering/IEnvironmentSource.h" // complete type for the feature's source member
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/ViewExposureCompensation.h"
#include "Engine/Rendering/Pipeline/ViewExposureHistory.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/Pipeline/ForwardFogKeywords.h"
#include "Engine/Rendering/SkyBackdrop.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Logger/Logger.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Sky/SkyPlanet.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "Types/Fnv1a.h"

#include <nlohmann/json.hpp>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <optional>

namespace GameEngine::Engine::Renderer { using namespace ::GameEngine::Rendering; }

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;

static constexpr float kDefaultHalfFovDeg = 30.0f;
static constexpr float kDefaultAspect = 16.0f / 9.0f;
static constexpr uint32_t kFallbackViewportWidth = 1280;
static constexpr uint32_t kFallbackViewportHeight = 720;
static constexpr uint32_t kSkyComputeWorkgroupSize = 8;
static constexpr float kProjectionEpsilon = 1e-6f;
// sky_render.frag: skyboxParams.y >= 0 selects HDRI path (intensity may be 0 for black sky).
// Sentinel selects procedural/analytic sky so zero intensity is not confused with "no HDRI".
static constexpr float kSkyHdriProceduralSentinel = -1.0f;

static constexpr uint32_t DivCeil(uint32_t a, uint32_t b) { return (a + b - 1) / b; }

// The falling stars in the sky at once at most: each slot flies one in every kFallingStarSlots x the
// interval (sky_meteor.glsl), and at the shortest interval a slot's window still holds its longest flight.
static constexpr uint32_t kFallingStarSlots = 4;

static uint32_t FallingStarSlots(const Rendering::SkySettings& settings)
{
    return settings.fallingStarsEnabled ? kFallingStarSlots : 0u;
}

static void FillAtmosphereFromSettings(const Rendering::SkySettings& settings, Rendering::AtmosphereParametersGPU& atmo)
{
    Rendering::SkyRenderer::FillDefaultAtmosphere(atmo, settings.planet);
    atmo.groundAlbedo[0] = settings.groundAlbedo.r;
    atmo.groundAlbedo[1] = settings.groundAlbedo.g;
    atmo.groundAlbedo[2] = settings.groundAlbedo.b;
    atmo.groundBrightness = settings.groundBrightness;
    atmo.groundNightColor[0] = settings.groundNightColor.r;
    atmo.groundNightColor[1] = settings.groundNightColor.g;
    atmo.groundNightColor[2] = settings.groundNightColor.b;
    atmo.groundNightColorStd140Pad = 0.0f;
    atmo.groundHorizonColor[0] = settings.groundHorizonColor.r;
    atmo.groundHorizonColor[1] = settings.groundHorizonColor.g;
    atmo.groundHorizonColor[2] = settings.groundHorizonColor.b;
    atmo.groundHorizonColorStd140Pad = 0.0f;
    atmo.groundHorizonNightColor[0] = settings.groundHorizonNightColor.r;
    atmo.groundHorizonNightColor[1] = settings.groundHorizonNightColor.g;
    atmo.groundHorizonNightColor[2] = settings.groundHorizonNightColor.b;
    atmo.nightSkyHorizonColor[0] = settings.nightSkyHorizonColor.r;
    atmo.nightSkyHorizonColor[1] = settings.nightSkyHorizonColor.g;
    atmo.nightSkyHorizonColor[2] = settings.nightSkyHorizonColor.b;
    atmo.nightSkyHorizonColorStd140Pad = 0.0f;
    atmo.groundHorizonDayCosWidth = settings.groundHorizonCosWidth;
    atmo.groundHorizonNightCosWidth = settings.groundHorizonNightCosWidth;
    atmo.belowHorizonBlendSharpness = settings.belowHorizonBlendSharpness;
    atmo.belowHorizonDarkness = settings.belowHorizonDarkness;
    atmo.belowHorizonDarkColor[0] = settings.belowHorizonDarkColor.r;
    atmo.belowHorizonDarkColor[1] = settings.belowHorizonDarkColor.g;
    atmo.belowHorizonDarkColor[2] = settings.belowHorizonDarkColor.b;
    atmo.belowHorizonMode = settings.belowHorizonMode;
    atmo.groundHazeStrength = settings.groundHazeStrength;
}

// The camera's world-space basis, in unit directions.
struct CameraVectors
{
    Mathematics::Vector3 Forward;
    Mathematics::Vector3 Up;
    Mathematics::Vector3 Right;
};

// Extracts camera basis vectors from a column-major LH view matrix
// (glm::lookAtLH). The upper-left 3x3 rows are right/up/forward directly in LH;
// no sign flip is needed on forward.
static CameraVectors ExtractCameraVectors(const Rendering::CameraData& cam)
{
    const Mathematics::Matrix4x4& v = cam.view;
    CameraVectors out;
    out.Right   = Mathematics::Vector3(v[0][0], v[1][0], v[2][0]);
    out.Up      = Mathematics::Vector3(v[0][1], v[1][1], v[2][1]);
    out.Forward = Mathematics::Vector3(v[0][2], v[1][2], v[2][2]);
    return out;
}

// Perspective LH projections leave proj[3][3] at 0 because clip.w = view.z.
// Orthographic projections preserve w = 1, so proj[3][3] == 1 distinguishes the two.
static bool IsOrthographicProjection(const Rendering::CameraData& cam)
{
    return std::abs(cam.proj[3][3] - 1.0f) < kProjectionEpsilon;
}

// Returns 0.0 for orthographic projections as a sentinel; the sky/star shaders
// treat tanHalfFovY <= 0 as "render the 2D backdrop path" (vertical gradient
// for the sky, NDC-mapped star positions) instead of the perspective ray fan.
static float ExtractTanHalfFovY(const Rendering::CameraData& cam)
{
    if (IsOrthographicProjection(cam))
        return 0.0f;
    float p5 = cam.proj[1][1];
    if (std::abs(p5) < kProjectionEpsilon)
        return std::tan(Mathematics::ToRadians(kDefaultHalfFovDeg));
    return 1.0f / std::abs(p5);
}

static float ExtractAspect(const Rendering::CameraData& cam)
{
    float p0 = cam.proj[0][0];
    float p5 = cam.proj[1][1];
    if (std::abs(p0) < kProjectionEpsilon)
        return kDefaultAspect;
    return std::abs(p5) / std::abs(p0);
}

// Populates SkyUBOGPU fields from settings. Camera and viewport fields
// are left at zero and must be filled by the caller for passes that need them.
static void FillSkyUBOFromSettings(const Rendering::SkySettings& settings, SkyUBOGPU& ubo)
{
    ubo.exposureEV = settings.exposureEV;
    ubo.pad0 = settings.sunSize2D;
    ubo.pad1 = settings.moonSize2D;
    ubo.skyPan2D = settings.skyPan2D;
    ubo.sunDirection[0] = settings.scatteringSunDir[0];
    ubo.sunDirection[1] = settings.scatteringSunDir[1];
    ubo.sunDirection[2] = settings.scatteringSunDir[2];
    // The one place the drawn sun size is decided: the physical radius scaled by the stylistic
    // multiplier, so sky_render.frag draws whatever it is given. Radius and brightness stay one
    // decision — the shader derives the disc's radiance from the solid angle the drawn radius
    // covers, so an oversized radius does not brighten the sun, it flattens it. A hidden sun
    // still uploads exactly 0: the shader treats that as "no disc", and sun_disc.glsl floors the
    // radius it divides by so the zero cannot reach SceneColor as a NaN.
    ubo.sunAngularRadius = settings.showSunDisk ? kSunAngularRadiusRad * settings.sunSize : 0.0f;
    ubo.moonDirection[0] = settings.moonDirWS[0];
    ubo.moonDirection[1] = settings.moonDirWS[1];
    ubo.moonDirection[2] = settings.moonDirWS[2];
    ubo.moonIntensity = settings.showMoonDisk ? settings.moonIntensity : 0.0f;
    ubo.moonAngularRadius = settings.moonAngularRadius;
    ubo.skyRotateAroundZenithRadians = 0.0f;
    ubo.moonUboPad2 = settings.moonExposureEV;
    ubo.sunColor[0] = settings.primarySunColor.r;
    ubo.sunColor[1] = settings.primarySunColor.g;
    ubo.sunColor[2] = settings.primarySunColor.b;
    ubo.sunIntensity = settings.primarySunIntensity;
    ubo.timeOfDayHours = settings.timeOfDayHours;

    ubo.nightSkyBlend = settings.nightSkyBlend;
    ubo.skyTimeSeconds = settings.skyTimeSeconds;

    ubo.starModel[0] = settings.starLimitingMagnitude;
    ubo.starModel[1] = settings.starHighlightCompression;
    ubo.starModel[2] = settings.starTwinkleAmount;
    ubo.starModel[3] = settings.starTwinkleRate;
    ubo.starShape[0] = settings.starCoreScale;
    ubo.starShape[1] = settings.starSpikes;
    ubo.starShape[2] = settings.starSpikeLength;
    ubo.starShape[3] = static_cast<float>(settings.starShape);

    ubo.skyboxParams[0] = settings.environmentTexture.IsValid() ? settings.skyboxRotationRadians : 0.0f;
    ubo.skyboxParams[1] = settings.environmentTexture.IsValid() ? settings.hdriIntensity : kSkyHdriProceduralSentinel;
    ubo.skyboxParams[2] = settings.starGlow;
    // The star observer: 1 = the eye (glare, the faint fade), 0 = a camera.
    ubo.skyboxParams[3] = settings.starObserver == 0 ? 1.0f : 0.0f;

    ubo.fallingStarParams[0] = static_cast<float>(FallingStarSlots(settings));
    ubo.fallingStarParams[1] = settings.fallingStarIntervalSeconds;

    // Gradient sky: .rgb already scene-linear (intensity folded in by the system). The mode
    // sentinel rides gradientSkyTop.w: an HDRI backdrop wins (it is a separate component path),
    // so gradient is only active when there is no environment texture.
    const bool gradientMode = ClassifySkyBackdrop(settings) == SkyBackdropKind::Gradient;
    const ColorLinear& top = settings.gradientSkyTopColor;
    const ColorLinear& horizon = settings.gradientSkyHorizonColor;
    const ColorLinear& bottom = settings.gradientSkyBottomColor;
    ubo.gradientSkyTop = Mathematics::Vector4(top.r, top.g, top.b, gradientMode ? 1.0f : -1.0f);
    ubo.gradientSkyHorizon = Mathematics::Vector4(horizon.r, horizon.g, horizon.b, 0.0f);
    ubo.gradientSkyBottom = Mathematics::Vector4(bottom.r, bottom.g, bottom.b, 0.0f);
}

// The sky UBO a sky-view LUT is baked with, for the LUT's eye position.
static SkyUBOGPU MakeSkyViewLutSkyUbo(const Rendering::SkySettings& settings, const Mathematics::Vector3& eyePosition)
{
    SkyUBOGPU ubo{};
    FillSkyUBOFromSettings(settings, ubo);
    ubo.cameraPosition[0] = eyePosition.x;
    ubo.cameraPosition[1] = eyePosition.y;
    ubo.cameraPosition[2] = eyePosition.z;
    // Its sun term is the sun's own source; the moon is its second term
    // (moonDirection / moonIntensity), so neither carries the handover.
    ubo.sunColor = Mathematics::Vector3(settings.sunSourceColor.r, settings.sunSourceColor.g, settings.sunSourceColor.b);
    ubo.sunIntensity = settings.sunSourceIntensity;
    return ubo;
}

// Folds `bytes` into the FNV-1a digest `h`. Stable across runs.
static void MixDigest(uint64_t& h, const void* data, size_t bytes)
{
    h = GameEngine::Hashing::Fnv1a64(data, bytes, h);
}

// Digest of the settings the multiscatter and sky-view LUT bakes read. Used by the dirty gates to
// skip the dispatches when nothing a LUT depends on has changed. Saves ~0.026 ms / frame on static
// skies (the common editor-idle case).
//
// IMPORTANT: only hash the fields the LUT shaders actually read. SkyEnvironmentSystem updates
// settings.skyTimeSeconds and several other fields every frame (for the stars' twinkle and the falling
// stars, animated in the star billboard pass), but the LUT shaders don't sample those; hashing them would force
// redundant LUT recomputes every frame and defeat the gate.
//
// LUT shader inputs (see sky_view_lut.comp main()):
//   - uSky.sunDirectionWS   (settings.scatteringSunDir)
//   - uSky.sunColor         (settings.sunSourceColor, the LUT pass's own fill)
//   - uSky.sunIntensity     (settings.sunSourceIntensity, the LUT pass's own fill)
//   - uSky.moonDirectionWS  (settings.moonDirWS)
//   - uSky.moonIntensity    (settings.moonIntensity, 0 while the moon is hidden)
//   - all uAtmos.* fields   (filled from settings via FillAtmosphereFromSettings)
//   - uSky.cameraPositionWS (sky-view only: the LUT's eye, see SkyViewLutDigest)
static uint64_t ComputeSkyLutSettingsDigest(const Rendering::SkySettings& settings)
{
    Rendering::AtmosphereParametersGPU atmo{};
    FillAtmosphereFromSettings(settings, atmo);

    uint64_t h = GameEngine::Hashing::kFnv1a64OffsetBasis;
    // Atmosphere block in its entirety.
    MixDigest(h, &atmo, sizeof(atmo));
    // Only the sun and moon SkyUBO fields the LUT shaders actually consume.
    MixDigest(h, &settings.scatteringSunDir, sizeof(settings.scatteringSunDir));
    MixDigest(h, &settings.sunSourceColor, sizeof(settings.sunSourceColor));
    MixDigest(h, &settings.sunSourceIntensity, sizeof(settings.sunSourceIntensity));
    // The moon reaches the kernel only while it lights the sky, so a hidden moon's direction does not
    // re-bake the LUT.
    const float moonIntensity = settings.showMoonDisk ? settings.moonIntensity : 0.0f;
    MixDigest(h, &moonIntensity, sizeof(moonIntensity));
    if (moonIntensity > 0.0f)
        MixDigest(h, &settings.moonDirWS, sizeof(settings.moonDirWS));
    return h;
}

// The digest of the atmosphere block alone: the sky irradiance table is per unit white sun, so the
// sun and the moon do not enter it.
static uint64_t ComputeSkyAtmosphereDigest(const Rendering::SkySettings& settings)
{
    Rendering::AtmosphereParametersGPU atmo{};
    FillAtmosphereFromSettings(settings, atmo);
    uint64_t h = GameEngine::Hashing::kFnv1a64OffsetBasis;
    MixDigest(h, &atmo, sizeof(atmo));
    return h;
}

// The local up at a sky-view LUT's eye: the up of the ground under it.
static Mathematics::Vector3 SkyViewLutEyeUp(const Rendering::SkySettings& settings, const Rendering::SkyViewLutEye& eye)
{
    return Rendering::ResolveSkyPlanetEye(Mathematics::WorldPosition::FromVector3(eye.Position), settings.planet).Up;
}

// Meters: the height of a sky-view LUT's eye over the planet's surface.
static float SkyViewLutEyeAltitude(const Rendering::SkySettings& settings, const Rendering::SkyViewLutEye& eye)
{
    return eye.Altitude * settings.planet.AtmosphereScale();
}

// A sky-view LUT's digest: the settings digest and the LUT's eye. On the flat planet a camera
// moving inside its band leaves the digest unchanged; on a spherical planet a turn of the local up
// changes it. Two LUTs with the same eye have the same digest.
static uint64_t SkyViewLutDigest(uint64_t settingsDigest, const Rendering::SkyViewLutEye& eye)
{
    uint64_t h = settingsDigest;
    MixDigest(h, &eye.Band, sizeof(eye.Band));
    MixDigest(h, &eye.Position, sizeof(eye.Position));
    return h;
}

// True when Sky Horizon height fog samples the sky backdrop texture (physical sky-view LUT or HDRI)
// and therefore needs the precomputed horizon ring mean.
static bool NeedsSkyHorizonMean(const Rendering::SkySettings& settings)
{
    const SkyBackdropKind kind = ClassifySkyBackdrop(settings);
    if (kind == SkyBackdropKind::Hdri)
        return true;
    return kind == SkyBackdropKind::Atmosphere &&
           settings.belowHorizonMode != static_cast<uint32_t>(Rendering::SkyBelowHorizonMode::StylizedGround);
}

static bool AnyViewUsesSkyHorizonFog(const Engine::Renderer::RenderServices& rs)
{
    for (const auto& view : rs.Views().GetViews())
    {
        if (!view.Participates() || view.worldPaused)
            continue;
        const PostProcessSettings post = rs.GetEffectivePostProcessSettings(view.id, view.worldId);
        if (post.IsHeightFogActive() &&
            post.HeightFogColorMode == static_cast<int32>(::GameEngine::Components::HeightFogColorMode::SkyHorizon))
            return true;
    }
    return false;
}

// True when the frame declares the horizon ring mean pass: the backdrop needs the mean and a live view uses
// Sky Horizon fog. Declare and RequestPipelinesAhead both use it.
static bool DeclaresSkyHorizonMean(const Engine::Renderer::RenderServices& rs, const Rendering::SkySettings& settings)
{
    return NeedsSkyHorizonMean(settings) && AnyViewUsesSkyHorizonFog(rs);
}

static uint64_t ComputeAtmosphereHorizonMeanDigest(uint64_t skyViewDigest)
{
    uint64_t digest = GameEngine::Hashing::kFnv1a64OffsetBasis;
    const uint8_t kindTag = static_cast<uint8_t>(SkyBackdropKind::Atmosphere);
    MixDigest(digest, &kindTag, sizeof(kindTag));
    MixDigest(digest, &skyViewDigest, sizeof(skyViewDigest));
    return digest;
}

static uint64_t ComputeHdriHorizonMeanDigest(Rendering::TextureHandle envTexture, float azimuthOffsetRadians)
{
    uint64_t digest = GameEngine::Hashing::kFnv1a64OffsetBasis;
    const uint8_t kindTag = static_cast<uint8_t>(SkyBackdropKind::Hdri);
    MixDigest(digest, &kindTag, sizeof(kindTag));
    MixDigest(digest, &envTexture.id, sizeof(envTexture.id));
    MixDigest(digest, &azimuthOffsetRadians, sizeof(azimuthOffsetRadians));
    return digest;
}

// The camera the sky-view LUTs are baked for. One LUT serves every view, so one camera decides: the
// main camera over every world (ViewRegistry::FindMainCameraData), the camera the sun state's horizon
// dip reads. With no main camera, the eye stands on the ground at the planet's top.
static Mathematics::Vector3 ResolveSkyViewLutCamera(const Engine::Renderer::RenderServices& rs,
                                                    const Rendering::SkyPlanet& planet)
{
    const auto* camData = rs.Views().FindMainCameraData(0);
    return camData ? Engine::Renderer::CameraEye(*camData) - Mathematics::WorldPosition{}
                   : Mathematics::Vector3(static_cast<float>(planet.Center.X),
                                          static_cast<float>(planet.Center.Y) + planet.Radius,
                                          static_cast<float>(planet.Center.Z));
}

void SkyRenderNode::EnsureDescriptorSetDescs(const Rendering::SkyRenderer& renderer)
{
    // Cached once: the execute callbacks reuse these, never heap-allocating a
    // bindings vector per frame. Binding indices come from the renderer's
    // reflected slots (single source of truth with the pipeline layouts); the
    // descriptor types stay explicit.
    if (m_DescriptorSetDescsBuilt)
        return;
    m_DescriptorSetDescsBuilt = true;
    const Rendering::SkyRenderer::SkyBindingSlots& slots = renderer.GetBindingSlots();

    using Rendering::DescriptorType;
    constexpr uint32_t kCompute = Rendering::kShaderStageCompute;

    // The storage texel format has to reach the layout: WebGPU bind group
    // layouts declare it and reject a view whose format differs, while
    // Vulkan and Metal carry it on the view and ignore the layout. Left at
    // 0 the backend assumes RGBA8Unorm and every LUT dispatch is refused.
    // The transmittance and multiscatter LUTs hold ratios (a transmittance, a radiance per unit
    // sun illuminance), which binary16 keeps to 3 significant digits; the sky-view LUT holds
    // absolute radiance and takes SkyRenderer::SkyViewLutFormat.
    constexpr uint32_t kLutStorageFormat =
        static_cast<uint32_t>(Rendering::TextureFormat::R16G16B16A16_FLOAT);

    m_TransmittanceDSD.layout.bindings = {
        {slots.Transmittance.TransLUT, DescriptorType::StorageImage, 1, kCompute},
        {slots.Transmittance.Atmos, DescriptorType::UniformBuffer, 1, kCompute}
    };
        m_TransmittanceDSD.layout.bindings[0].storageTexelFormat = kLutStorageFormat;
    m_TransmittanceDSD.layout.debugName = "Sky.Transmittance";
    m_TransmittanceDSD.transient = true;
    m_TransmittanceDSD.debugName = "Sky.Transmittance.Set0";

    m_MultiscatterDSD.layout.bindings = {
        {slots.Multiscatter.MultiscatterLUT, DescriptorType::StorageImage, 1, kCompute},
        {slots.Multiscatter.TransmittanceLUT, DescriptorType::CombinedImageSampler, 1, kCompute},
        {slots.Multiscatter.Atmos, DescriptorType::UniformBuffer, 1, kCompute}
    };
        m_MultiscatterDSD.layout.bindings[0].storageTexelFormat = kLutStorageFormat;
    // The LUT chain filters rgba16f LUTs with linear samplers from compute.
    for (auto& b : m_MultiscatterDSD.layout.bindings)
        if (b.type == DescriptorType::CombinedImageSampler)
            b.imageFilterableFloat = true;
    m_MultiscatterDSD.layout.debugName = "Sky.MultiscatterLUT";
    m_MultiscatterDSD.transient = true;
    m_MultiscatterDSD.debugName = "Sky.MultiscatterLUT.Set0";

    m_SkyViewLutDSD.layout.bindings = {
        {slots.SkyViewLut.SkyViewLUT, DescriptorType::StorageImage, 1, kCompute},
        {slots.SkyViewLut.TransmittanceLUT, DescriptorType::CombinedImageSampler, 1, kCompute},
        {slots.SkyViewLut.Atmos, DescriptorType::UniformBuffer, 1, kCompute},
        {slots.SkyViewLut.Sky, DescriptorType::UniformBuffer, 1, kCompute},
        {slots.SkyViewLut.MultiscatterLUT, DescriptorType::CombinedImageSampler, 1, kCompute}
    };
        m_SkyViewLutDSD.layout.bindings[0].storageTexelFormat = static_cast<uint32_t>(
            Rendering::SkyRenderer::SkyViewLutFormat(renderer.GetDevice()->PreferredShaderSource()));
    for (auto& b : m_SkyViewLutDSD.layout.bindings)
        if (b.type == DescriptorType::CombinedImageSampler)
            b.imageFilterableFloat = true;
    m_SkyViewLutDSD.layout.debugName = "Sky.SkyViewLUT";
    m_SkyViewLutDSD.transient = true;
    m_SkyViewLutDSD.debugName = "Sky.SkyViewLUT.Set0";

    m_SkyIrradianceTableDSD.layout.bindings = {
        {slots.IrradianceTable.Table, DescriptorType::StorageBuffer, 1, kCompute},
        {slots.IrradianceTable.TransmittanceLUT, DescriptorType::CombinedImageSampler, 1, kCompute},
        {slots.IrradianceTable.Atmos, DescriptorType::UniformBuffer, 1, kCompute},
        {slots.IrradianceTable.MultiscatterLUT, DescriptorType::CombinedImageSampler, 1, kCompute}
    };
    for (auto& b : m_SkyIrradianceTableDSD.layout.bindings)
        if (b.type == DescriptorType::CombinedImageSampler)
            b.imageFilterableFloat = true;
    m_SkyIrradianceTableDSD.layout.debugName = "Sky.IrradianceTable";
    m_SkyIrradianceTableDSD.transient = true;
    m_SkyIrradianceTableDSD.debugName = "Sky.IrradianceTable.Set0";

    m_SkyHorizonMeanDSD.layout.bindings = {
        {slots.HorizonMean.Mean, DescriptorType::StorageBuffer, 1, kCompute},
        {slots.HorizonMean.SkyBackdrop, DescriptorType::CombinedImageSampler, 1, kCompute},
        {slots.HorizonMean.Params, DescriptorType::UniformBuffer, 1, kCompute}
    };
    for (auto& b : m_SkyHorizonMeanDSD.layout.bindings)
        if (b.type == DescriptorType::CombinedImageSampler)
            b.imageFilterableFloat = true;
    m_SkyHorizonMeanDSD.layout.debugName = "Sky.HorizonMean";
    m_SkyHorizonMeanDSD.transient = true;
    m_SkyHorizonMeanDSD.debugName = "Sky.HorizonMean.Set0";
}

bool SkyRenderNode::Initialize(std::string nodeId, std::string nodeJson, std::string* outError)
{
    m_Id = std::move(nodeId);
    m_Json = std::move(nodeJson);

    try
    {
        const auto j = nlohmann::json::parse(m_Json);
        if (j.contains("output") && j["output"].is_string())
            m_OutputRef = j["output"].get<std::string>();
    }
    catch (const std::exception& e)
    {
        if (outError)
            *outError = std::string("SkyRenderNode JSON parse error: ") + e.what();
        return false;
    }

    return true;
}

void SkyRenderNode::RebuildPassNames(const std::string& pipelineName)
{
    m_CachedPipelineName = pipelineName;
    std::string prefix = "Pipeline." + pipelineName + "." + m_Id + ".";
    m_TransmittancePassName = prefix + "Transmittance";
    m_MultiscatterPassName = prefix + "MultiscatterLUT";
    m_SkyViewLutPassName = prefix + "SkyViewLUT";
    m_SkyHorizonMeanPassName = prefix + "HorizonMean";
    m_SurfaceSkyViewLutPassName = prefix + "SurfaceSkyViewLUT";
    m_SkyIrradianceTablePassName = prefix + "SkyIrradianceTable";
}

Rendering::BufferHandle SkyRenderNode::GetOrCreatePerViewSkyUBO(
    Rendering::IDevice* dev, uint32_t viewKey, uint32_t slot)
{
    auto& entry = m_PerViewUBOs.GetOrInsert(viewKey);
    if (!entry.skyUBO[slot].IsValid())
    {
        Rendering::BufferDesc bd{};
        bd.size = sizeof(SkyUBOGPU);
        bd.usage = static_cast<uint32_t>(Rendering::BufferUsage::Uniform);
        bd.memoryUsage = Rendering::BufferMemoryUsage::Upload;
        bd.flags = Rendering::BufferCreateFlags::PersistentlyMapped;
        bd.debugName = "Sky_PerView_SkyUBO";
        entry.skyUBO[slot] = dev->CreateBuffer(bd);
    }
    return entry.skyUBO[slot];
}

SkyRenderNode::~SkyRenderNode()
{
    if (m_Device)
    {
        for (auto& [viewKey, perView] : m_PerViewUBOs)
        {
            for (auto& buf : perView.skyUBO)
            {
                if (buf.IsValid())
                    m_Device->DestroyBuffer(buf);
                buf = {};
            }
        }
    }
    m_PerViewUBOs.Clear();
}

void SkyRenderNode::Declare(RenderPipelineInstance& instance, const PipelineDeclareContext& ctx)
{
    auto& rs = ctx.Services;
    auto* device = rs.GetDevice();
    if (!device)
        return;
    m_Device = device;

    auto& sky = rs.EnsureFeature<SkyRenderFeature>();
    if (!sky.IsInitialized() && !sky.Initialize(device))
    {
        LOG_ERROR("SkyRenderNode: failed to initialize SkyRenderFeature");
        return;
    }

    // Inactive sky declares NOTHING — the Disable/Reenable/Invalidate dances
    // die here: the world arm re-decides Clear-vs-Load per frame from the
    // backdrop flag, which DeclareForView simply doesn't set.
    // Every path that bakes no surface LUT this frame leaves the lighting on the camera's LUT.
    sky.GetRenderer().SetLightingNeedsSurfaceSkyViewLut(false);
    if (!sky.HasActiveSettings())
    {
        if (!m_WarnedNoComponent)
        {
            LOG_WARNING("SkyRender pass is active but no SkyEnvironment component found in scene.");
            m_WarnedNoComponent = true;
        }
        return;
    }
    m_WarnedNoComponent = false;

    const auto& settings = sky.GetSettings();
    const SkyBackdropKind backdropKind = ClassifySkyBackdrop(settings);
    if (backdropKind == SkyBackdropKind::Gradient)
        return; // constant horizon color: no LUT bake or horizon ring mean needed

    auto& renderer = sky.GetRenderer();
    EnsureDescriptorSetDescs(renderer);
    const auto& pipelineName = instance.GetBlueprint().pipelineName;
    if (pipelineName != m_CachedPipelineName)
        RebuildPassNames(pipelineName);

    if (backdropKind == SkyBackdropKind::Hdri)
    {
        if (DeclaresSkyHorizonMean(rs, settings))
        {
            const RenderGraph::RGTexture hdriBackdrop = ctx.Frame.ImportExternalTexture(
                "Sky_Backdrop_Source", settings.environmentTexture, Rendering::ResourceState::ShaderResource);
            const uint64_t hdriDigest =
                ComputeHdriHorizonMeanDigest(settings.environmentTexture, settings.skyboxRotationRadians);
            DeclareSkyHorizonMean(ctx, renderer, hdriBackdrop, settings.environmentTexture,
                                  rs.Textures().GetSampler(Rendering::SamplerPreset::LinearRepeat), hdriDigest,
                                  std::nullopt, settings.skyboxRotationRadians, /*averageAlongRow=*/true);
        }
        return;
    }

    // LUT imports at their HONEST state: never-computed content is
    // discardable (Common → Undefined first transition); computed LUTs are
    // sampled-persisted across frames. Dedup-by-handle makes the per-view
    // draw's re-imports land on these same ids.
    const uint64_t digest = ComputeSkyLutSettingsDigest(settings);
    const Rendering::SkyPlanet planet = settings.planet;
    const Mathematics::Vector3 lutCamera = ResolveSkyViewLutCamera(rs, planet);
    const Rendering::SkyViewLutEye lutEye = Rendering::ResolveSkyViewLutEye(lutCamera, planet);
    const uint64_t skyViewDigest = SkyViewLutDigest(digest, lutEye);
    const bool transCurrent = renderer.IsTransmittanceCurrentFor(planet);
    const bool multiscatterCurrent = renderer.IsMultiscatterCurrentFor(digest);
    const bool skyViewCurrent = renderer.SkyViewLutState(Rendering::SkyViewLut::Camera).IsCurrentFor(skyViewDigest);
    const RenderGraph::RGTexture trans = ctx.Frame.ImportExternalTexture(
        "Sky_Transmittance_LUT", renderer.GetTransmittanceLutTexture(),
        transCurrent ? Rendering::ResourceState::ShaderResource
                     : Rendering::ResourceState::Common);
    const RenderGraph::RGTexture multiscatter = ctx.Frame.ImportExternalTexture(
        "Sky_Multiscatter_LUT", renderer.GetMultiscatterLutTexture(),
        multiscatterCurrent ? Rendering::ResourceState::ShaderResource
                            : Rendering::ResourceState::Common);
    // The format makes the LUT readable by the render graph's readback (capture_resource).
    const RenderGraph::RGTexture skyView = ctx.Frame.ImportExternalTexture(
        "Sky_View_LUT", renderer.GetSkyViewLutTexture(),
        skyViewCurrent ? Rendering::ResourceState::ShaderResource
                       : Rendering::ResourceState::Common,
        Rendering::SkyRenderer::SkyViewLutFormat(renderer.GetDevice()->PreferredShaderSource()));

    // Dirty gates AT DECLARATION (the activation predicates' immediate-mode
    // form). Settings digests, plus the sky-view LUT's eye (its band; on a
    // spherical planet also its ground point); never raw depth inputs.
    auto* rendererPtr = &renderer;
    auto* skyPtr = &sky;
    if (!transCurrent)
    {
        ctx.Frame.AddComputePass(
            m_TransmittancePassName.c_str(), Rendering::PassPhase::kEarlySetup,
            [&](RenderGraph::RGPassBuilder& p) { p.Write(trans, RenderGraph::RGTextureWrite::Storage); },
            [this, rendererPtr, planet](RenderGraph::RGContext& c)
            {
                auto* cl = c.Cmd;
                auto* dev = c.GetDevice();
                if (!cl || !dev)
                    return;

                Rendering::AtmosphereParametersGPU atmo{};
                Rendering::SkyRenderer::FillDefaultAtmosphere(atmo, planet);

                const uint32_t slot = rendererPtr->GetFrameSlot(dev);
                Rendering::BufferHandle buf = rendererPtr->GetTransmittanceAtmoUBO(slot);
                void* data = dev->MapBuffer(buf);
                if (!data)
                    return;
                std::memcpy(data, &atmo, sizeof(atmo));
                dev->UnmapBuffer(buf);

                auto pipe = c.GetOrCreatePipelineVariant(rendererPtr->EnsureTransmittanceId(*dev));
                if (!pipe.IsValid())
                    return; // no latch: the dirty gate re-declares next frame
                const auto& slots = rendererPtr->GetBindingSlots().Transmittance;
                auto ds = dev->CreateDescriptorSet(m_TransmittanceDSD);
                dev->UpdateStorageImageBinding(ds, slots.TransLUT,
                                               rendererPtr->GetTransmittanceLutTexture());
                dev->UpdateBufferBinding(ds, slots.Atmos, buf, 0, sizeof(atmo));

                cl->SetPipeline(pipe);
                cl->BindDescriptorSet(0, ds, pipe);
                const auto& cfg = rendererPtr->GetConfig();
                cl->Dispatch(DivCeil(cfg.transmittanceLutWidth, kSkyComputeWorkgroupSize),
                             DivCeil(cfg.transmittanceLutHeight, kSkyComputeWorkgroupSize), 1);
                rendererPtr->MarkTransmittanceComputed(planet);
            });
    }
    if (!multiscatterCurrent)
    {
        ctx.Frame.AddComputePass(
            m_MultiscatterPassName.c_str(), Rendering::PassPhase::kEarlySetup,
            [&](RenderGraph::RGPassBuilder& p)
            {
                // Read the transmittance LUT (Sampled) and write the multiscatter
                // LUT (Storage). These access edges make RG order this pass after
                // transmittance and before sky-view (which reads multiscatter).
                p.Read(trans, RenderGraph::RGTextureRead::Sampled);
                p.Write(multiscatter, RenderGraph::RGTextureWrite::Storage);
            },
            [this, rendererPtr, skyPtr](RenderGraph::RGContext& c)
            {
                auto* cl = c.Cmd;
                auto* dev = c.GetDevice();
                if (!cl || !dev)
                    return;

                Rendering::AtmosphereParametersGPU atmo{};
                FillAtmosphereFromSettings(skyPtr->GetSettings(), atmo);

                const uint32_t slot = rendererPtr->GetFrameSlot(dev);
                Rendering::BufferHandle bAtmo = rendererPtr->GetMultiscatterAtmoUBO(slot);
                void* pAtmo = dev->MapBuffer(bAtmo);
                if (!pAtmo)
                    return;
                std::memcpy(pAtmo, &atmo, sizeof(atmo));
                dev->UnmapBuffer(bAtmo);

                auto pipe = c.GetOrCreatePipelineVariant(rendererPtr->EnsureMultiscatterId(*dev));
                if (!pipe.IsValid())
                    return; // no latch: the dirty gate re-declares next frame
                const auto& slots = rendererPtr->GetBindingSlots().Multiscatter;
                auto ds = dev->CreateDescriptorSet(m_MultiscatterDSD);
                dev->UpdateStorageImageBinding(ds, slots.MultiscatterLUT,
                                               rendererPtr->GetMultiscatterLutTexture());
                dev->UpdateCombinedImageSamplerBinding(ds, slots.TransmittanceLUT,
                                                       rendererPtr->GetTransmittanceLutTexture(),
                                                       rendererPtr->GetLinearSampler());
                dev->UpdateBufferBinding(ds, slots.Atmos, bAtmo, 0, sizeof(atmo));

                cl->SetPipeline(pipe);
                cl->BindDescriptorSet(0, ds, pipe);
                const auto& cfg = rendererPtr->GetConfig();
                cl->Dispatch(DivCeil(cfg.multiscatterLutSize, kSkyComputeWorkgroupSize),
                             DivCeil(cfg.multiscatterLutSize, kSkyComputeWorkgroupSize), 1);
                rendererPtr->MarkMultiscatterComputed(
                    ComputeSkyLutSettingsDigest(skyPtr->GetSettings()));
            });
    }
    if (!skyViewCurrent)
    {
        renderer.SkyViewLutState(Rendering::SkyViewLut::Camera)
            .MarkDeclared(skyViewDigest, SkyViewLutEyeUp(settings, lutEye), SkyViewLutEyeAltitude(settings, lutEye));
        ctx.Frame.AddComputePass(
            m_SkyViewLutPassName.c_str(), Rendering::PassPhase::kEarlySetup,
            [&](RenderGraph::RGPassBuilder& p)
            {
                p.Read(trans, RenderGraph::RGTextureRead::Sampled);
                p.Read(multiscatter, RenderGraph::RGTextureRead::Sampled);
                p.Write(skyView, RenderGraph::RGTextureWrite::Storage);
            },
            [this, rendererPtr, skyPtr, lutEye](RenderGraph::RGContext& c)
            { RecordCameraSkyViewLut(c, *rendererPtr, skyPtr->GetSettings(), lutEye); });
        // Every later import of a computed LUT claims ShaderResource, so the frame that writes it ends in ShaderReadOnly.
        ctx.Frame.MarkOutput(skyView, RenderGraph::RGImageLayout::ShaderReadOnly);
    }
    if (DeclaresSkyHorizonMean(rs, settings))
    {
        DeclareSkyHorizonMean(ctx, renderer, skyView, renderer.GetSkyViewLutTexture(),
                              rs.Textures().GetSampler(Rendering::SamplerPreset::LinearRepeat),
                              ComputeAtmosphereHorizonMeanDigest(skyViewDigest), skyViewDigest, 0.0f,
                              /*averageAlongRow=*/false);
    }
    renderer.PollSkyIrradianceTable();
    DeclareSkyIrradianceTable(ctx, renderer, settings, trans, multiscatter);

    // The image-based lighting bakes from the sky over the ground under the camera, at the ground's
    // bake height, which follows the ground at a limited speed on the clock. When the camera's eye is at that
    // height, the camera's LUT has that eye. Else the surface LUT has it, baked when fresh or stale.
    const auto* ibl = rs.GetFeature<ImageBasedLightingFeature>();
    const std::optional<float> cubesBakeAltitude =
        ibl ? std::optional<float>(ibl->GetSkyBakeEyeAltitude() / planet.AtmosphereScale()) : std::nullopt;
    const float bakeAltitude =
        renderer.TrackSurfaceBakeAltitude(settings, lutCamera, Time::GetCumulativeSeconds(), cubesBakeAltitude);
    const Rendering::SkyViewLutEye surfaceEye = Rendering::ResolveSurfaceSkyViewLutEye(lutCamera, planet, bakeAltitude);
    if (surfaceEye.Altitude == lutEye.Altitude)
        return;
    renderer.SetLightingNeedsSurfaceSkyViewLut(true);
    const uint64_t surfaceDigest = SkyViewLutDigest(digest, surfaceEye);
    if (!renderer.EnsureSurfaceSkyViewLut())
        return;
    if (renderer.SkyViewLutState(Rendering::SkyViewLut::Surface).IsCurrentFor(surfaceDigest))
        return;
    const RenderGraph::RGTexture surfaceSkyView = renderer.ImportSurfaceSkyViewLut(ctx.Frame);
    const auto skyUpload = ctx.Frame.AllocUpload<SkyUBOGPU>();
    if (!skyUpload.Valid())
        return;
    *skyUpload.Ptr = MakeSkyViewLutSkyUbo(settings, surfaceEye.Position);
    renderer.SkyViewLutState(Rendering::SkyViewLut::Surface)
        .MarkDeclared(surfaceDigest, SkyViewLutEyeUp(settings, surfaceEye), SkyViewLutEyeAltitude(settings, surfaceEye));
    ctx.Frame.AddComputePass(
        m_SurfaceSkyViewLutPassName.c_str(), Rendering::PassPhase::kEarlySetup,
        [&](RenderGraph::RGPassBuilder& p)
        {
            p.Read(trans, RenderGraph::RGTextureRead::Sampled);
            p.Read(multiscatter, RenderGraph::RGTextureRead::Sampled);
            p.Write(surfaceSkyView, RenderGraph::RGTextureWrite::Storage);
        },
        [this, rendererPtr, skyPtr, surfaceSkyView, surfaceDigest, surfaceEye, skyBuffer = skyUpload.Buffer,
         skyOffset = skyUpload.Offset](RenderGraph::RGContext& c)
        {
            const Rendering::SkySettings& s = skyPtr->GetSettings();
            if (RecordSkyViewLut(c, *rendererPtr, s, c.GetTexture(surfaceSkyView), skyBuffer, skyOffset))
                rendererPtr->SkyViewLutState(Rendering::SkyViewLut::Surface)
                    .MarkComputed(surfaceDigest, SkyViewLutEyeUp(s, surfaceEye), SkyViewLutEyeAltitude(s, surfaceEye));
        });
    // Often no pass samples the LUT in the frame that writes it, and every later import claims
    // ShaderResource. The export contract ends this frame with the LUT in ShaderReadOnly.
    ctx.Frame.MarkOutput(surfaceSkyView, RenderGraph::RGImageLayout::ShaderReadOnly);
}

void SkyRenderNode::DeclareSkyIrradianceTable(const PipelineDeclareContext& ctx, Rendering::SkyRenderer& renderer,
                                              const Rendering::SkySettings& settings, RenderGraph::RGTexture trans,
                                              RenderGraph::RGTexture multiscatter)
{
    const uint64_t atmosphereDigest = ComputeSkyAtmosphereDigest(settings);
    if (renderer.IsSkyIrradianceTableCurrentFor(atmosphereDigest))
        return;
    const auto atmoUpload = ctx.Frame.AllocUpload<Rendering::AtmosphereParametersGPU>();
    if (!atmoUpload.Valid())
        return;
    FillAtmosphereFromSettings(settings, *atmoUpload.Ptr);
    const Rendering::BufferHandle slot = renderer.BeginSkyIrradianceTableWrite(ctx.Frame, atmosphereDigest);
    if (!slot.IsValid())
        return;
    auto* rendererPtr = &renderer;
    ctx.Frame.AddComputePass(
        m_SkyIrradianceTablePassName.c_str(), Rendering::PassPhase::kEarlySetup,
        [&](RenderGraph::RGPassBuilder& p)
        {
            p.Read(trans, RenderGraph::RGTextureRead::Sampled);
            p.Read(multiscatter, RenderGraph::RGTextureRead::Sampled);
            p.PreventCulling();
        },
        [this, rendererPtr, slot, atmosphereDigest, atmoBuffer = atmoUpload.Buffer,
         atmoOffset = atmoUpload.Offset](RenderGraph::RGContext& c)
        {
            auto* cl = c.Cmd;
            auto* dev = c.GetDevice();
            if (!cl || !dev)
                return;
            auto pipe = c.GetOrCreatePipelineVariant(rendererPtr->EnsureSkyIrradianceTableId(*dev));
            if (!pipe.IsValid())
                return; // no latch: the gate declares the table again next frame
            const auto& slots = rendererPtr->GetBindingSlots().IrradianceTable;
            auto ds = dev->CreateDescriptorSet(m_SkyIrradianceTableDSD);
            dev->UpdateStorageBufferBinding(ds, slots.Table, slot, 0,
                                            Rendering::kSkyIrradianceTableCells * sizeof(Mathematics::Vector4));
            dev->UpdateCombinedImageSamplerBinding(ds, slots.TransmittanceLUT,
                                                   rendererPtr->GetTransmittanceLutTexture(),
                                                   rendererPtr->GetLinearSampler());
            dev->UpdateBufferBinding(ds, slots.Atmos, atmoBuffer, atmoOffset,
                                     sizeof(Rendering::AtmosphereParametersGPU));
            dev->UpdateCombinedImageSamplerBinding(ds, slots.MultiscatterLUT,
                                                   rendererPtr->GetMultiscatterLutTexture(),
                                                   rendererPtr->GetLinearSampler());
            cl->SetPipeline(pipe);
            cl->BindDescriptorSet(0, ds, pipe);
            cl->Dispatch(Rendering::kSkyIrradianceTableEntries, Rendering::kSkyIrradianceTableHeights, 1);
            rendererPtr->FinishSkyIrradianceTableWrite(cl, slot, atmosphereDigest);
        });
}

void SkyRenderNode::DeclareSkyHorizonMean(const PipelineDeclareContext& ctx, Rendering::SkyRenderer& renderer,
                                          RenderGraph::RGTexture backdropRg, Rendering::TextureHandle backdropTex,
                                          Rendering::SamplerHandle backdropSampler, uint64_t digest,
                                          std::optional<uint64_t> cameraSkyViewDigest, float azimuthOffsetRadians,
                                          bool averageAlongRow)
{
    // The one writer site: the frame's pool buffer holds this sky's key already, or this pass writes it after the LUT bake.
    const RenderGraph::RGBuffer meanBuffer = Rendering::SkyRenderer::ImportSkyHorizonMean(ctx.Frame);
    const uint64_t contentKey = Rendering::SkyRenderer::SkyHorizonMeanContentKey(digest);
    if (!meanBuffer.IsValid() || ctx.Frame.PersistentBufferContentKey(meanBuffer) == contentKey || !backdropRg.IsValid() ||
        !backdropTex.IsValid() || !backdropSampler.IsValid())
        return;

    const auto paramsUpload = ctx.Frame.AllocUpload<Rendering::SkyHorizonMeanParamsGPU>();
    if (!paramsUpload.Valid())
        return;
    paramsUpload.Ptr->azimuthOffsetRadians = azimuthOffsetRadians;
    paramsUpload.Ptr->averageAlongRow = averageAlongRow ? 1u : 0u;
    paramsUpload.Ptr->pad0 = 0.0f;
    paramsUpload.Ptr->pad1 = 0.0f;

    auto* rendererPtr = &renderer;
    ctx.Frame.AddComputePass(
        m_SkyHorizonMeanPassName.c_str(), Rendering::PassPhase::kEarlySetup,
        [backdropRg, meanBuffer](RenderGraph::RGPassBuilder& builder)
        {
            builder.Read(backdropRg, RenderGraph::RGTextureRead::SampledCompute);
            builder.Write(meanBuffer, RenderGraph::RGBufferWrite::Storage);
            builder.CommitsContentKey(meanBuffer);
        },
        [this, rendererPtr, meanBuffer, contentKey, cameraSkyViewDigest, backdropTex, backdropSampler,
         paramsBuffer = paramsUpload.Buffer, paramsOffset = paramsUpload.Offset](RenderGraph::RGContext& passCtx)
        {
            RecordSkyHorizonMean(passCtx, *rendererPtr, meanBuffer, contentKey, cameraSkyViewDigest, backdropTex,
                                 backdropSampler, paramsBuffer, paramsOffset);
        });
}

void SkyRenderNode::PatchHeightFogParamsWithSkyHorizonMean(
    ViewDeclare& d, Rendering::ViewId targetViewId, const PipelineBufferBindingRG& uploadedParams)
{
    if (!uploadedParams.IsValid())
        return;

    const PostProcessSettings post = d.Services.GetEffectivePostProcessSettings(d.View.id, d.View.worldId);
    if (!post.IsHeightFogActive() ||
        post.HeightFogColorMode != static_cast<int32>(::GameEngine::Components::HeightFogColorMode::SkyHorizon))
        return;

    auto* skyFeature = d.Services.GetFeature<SkyRenderFeature>();
    if (!skyFeature || !skyFeature->IsInitialized() || !skyFeature->HasActiveSettings() ||
        !NeedsSkyHorizonMean(skyFeature->GetSettings()))
        return;

    const RenderGraph::RGBuffer meanBuffer = Rendering::SkyRenderer::ImportSkyHorizonMean(d.Frame);
    if (!meanBuffer.IsValid())
        return;

    // Frame-slotted per-view device-local copy so overlapping frames in flight never alias.
    const uint32_t ringDepth = std::max(1u, d.Frame.Device()->GetFrameRingDepth());
    const uint32_t ringSlot = static_cast<uint32_t>(d.Frame.FrameIndex() % ringDepth);
    std::array<char, 64> bufferName{};
    std::snprintf(bufferName.data(), bufferName.size(), "HeightFogParams.SkyMean.View%u.Slot%u",
                  static_cast<uint32_t>(targetViewId), ringSlot);
    Rendering::BufferDesc desc{};
    desc.size = sizeof(HeightFogParamsUBO);
    desc.usage = static_cast<uint32_t>(Rendering::BufferUsage::Uniform | Rendering::BufferUsage::TransferDst |
                                       Rendering::BufferUsage::TransferSrc);
    desc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    desc.debugName = bufferName.data();
    const RenderGraph::RGBuffer patchedBuffer = d.Frame.ImportPersistentBuffer(bufferName.data(), desc);
    if (!patchedBuffer.IsValid())
        return;

    std::array<char, 64> passName{};
    std::snprintf(passName.data(), passName.size(), "Sky.HeightFogMean.View%u", static_cast<uint32_t>(targetViewId));
    d.Frame.AddComputePass(
        passName.data(), Rendering::PassPhase::kEarlySetup,
        [meanBuffer, patchedBuffer](RenderGraph::RGPassBuilder& builder)
        {
            builder.Read(meanBuffer, RenderGraph::RGBufferRead::CopySrc);
            builder.Write(patchedBuffer, RenderGraph::RGBufferWrite::CopyDst);
        },
        [sourceBuffer = uploadedParams.Buffer, sourceOffset = uploadedParams.Offset, meanBuffer,
         patchedBuffer](RenderGraph::RGContext& passCtx)
        {
            const Rendering::BufferHandle meanHandle = passCtx.GetBuffer(meanBuffer);
            const Rendering::BufferHandle dstHandle = passCtx.GetBuffer(patchedBuffer);
            if (!passCtx.Cmd || !sourceBuffer.IsValid() || !meanHandle.IsValid() || !dstHandle.IsValid())
                return;
            // Three disjoint ranges cover the whole UBO with no overlapping destination writes.
            constexpr size_t kMeanOffset = offsetof(HeightFogParamsUBO, skyHorizonMeanR);
            constexpr size_t kMeanBytes = 3u * sizeof(float);
            constexpr size_t kTailOffset = kMeanOffset + kMeanBytes;
            constexpr size_t kTailBytes = sizeof(HeightFogParamsUBO) - kTailOffset;
            passCtx.Cmd->CopyBuffer(sourceBuffer, dstHandle, kMeanOffset, sourceOffset, 0);
            passCtx.Cmd->CopyBuffer(meanHandle, dstHandle, kMeanBytes, 0, kMeanOffset);
            passCtx.Cmd->CopyBuffer(sourceBuffer, dstHandle, kTailBytes, sourceOffset + kTailOffset, kTailOffset);
        });

    const PipelineBufferBindingRG patched{d.Frame.PhysicalBuffer(patchedBuffer), 0, sizeof(HeightFogParamsUBO),
                                          patchedBuffer};
    d.PublishBufferForView(targetViewId, Names::Res::HeightFogParams, patched);
}

void SkyRenderNode::RecordCameraSkyViewLut(RenderGraph::RGContext& c, Rendering::SkyRenderer& renderer,
                                           const Rendering::SkySettings& s, const Rendering::SkyViewLutEye& eye) const
{
    auto* dev = c.GetDevice();
    if (!dev)
        return;
    const Rendering::BufferHandle bSky = renderer.GetSkyViewLutSkyUBO(renderer.GetFrameSlot(dev));
    void* pSky = dev->MapBuffer(bSky);
    if (!pSky)
        return;
    const SkyUBOGPU skyUbo = MakeSkyViewLutSkyUbo(s, eye.Position);
    std::memcpy(pSky, &skyUbo, sizeof(skyUbo));
    dev->UnmapBuffer(bSky);
    if (RecordSkyViewLut(c, renderer, s, renderer.GetSkyViewLutTexture(), bSky, 0))
        renderer.SkyViewLutState(Rendering::SkyViewLut::Camera)
            .MarkComputed(SkyViewLutDigest(ComputeSkyLutSettingsDigest(s), eye), SkyViewLutEyeUp(s, eye),
                          SkyViewLutEyeAltitude(s, eye));
}

bool SkyRenderNode::RecordSkyViewLut(RenderGraph::RGContext& c, Rendering::SkyRenderer& renderer,
                                     const Rendering::SkySettings& s, Rendering::TextureHandle lut,
                                     Rendering::BufferHandle skyBuffer, uint64_t skyOffset) const
{
    auto* cl = c.Cmd;
    auto* dev = c.GetDevice();
    if (!cl || !dev)
        return false;

    // Both LUTs in a frame write the same atmosphere bytes into this one UBO.
    Rendering::AtmosphereParametersGPU atmo{};
    FillAtmosphereFromSettings(s, atmo);
    Rendering::BufferHandle bAtmo = renderer.GetSkyViewLutAtmoUBO(renderer.GetFrameSlot(dev));
    void* pAtmo = dev->MapBuffer(bAtmo);
    if (!pAtmo)
        return false;
    std::memcpy(pAtmo, &atmo, sizeof(atmo));
    dev->UnmapBuffer(bAtmo);

    auto pipe = c.GetOrCreatePipelineVariant(renderer.EnsureSkyViewLutId(*dev));
    if (!pipe.IsValid())
        return false; // no latch: the dirty gate re-declares next frame
    const auto& slots = renderer.GetBindingSlots().SkyViewLut;
    auto ds = dev->CreateDescriptorSet(m_SkyViewLutDSD);
    dev->UpdateStorageImageBinding(ds, slots.SkyViewLUT, lut);
    dev->UpdateCombinedImageSamplerBinding(ds, slots.TransmittanceLUT, renderer.GetTransmittanceLutTexture(),
                                           renderer.GetLinearSampler());
    dev->UpdateBufferBinding(ds, slots.Atmos, bAtmo, 0, sizeof(atmo));
    dev->UpdateBufferBinding(ds, slots.Sky, skyBuffer, skyOffset, sizeof(SkyUBOGPU));
    dev->UpdateCombinedImageSamplerBinding(ds, slots.MultiscatterLUT, renderer.GetMultiscatterLutTexture(),
                                           renderer.GetLinearSampler());

    cl->SetPipeline(pipe);
    cl->BindDescriptorSet(0, ds, pipe);
    const auto& cfg = renderer.GetConfig();
    cl->Dispatch(DivCeil(cfg.skyViewLutWidth, kSkyComputeWorkgroupSize),
                 DivCeil(cfg.skyViewLutHeight, kSkyComputeWorkgroupSize), 1);
    return true;
}

void SkyRenderNode::RecordSkyHorizonMean(RenderGraph::RGContext& passCtx, Rendering::SkyRenderer& renderer,
                                         RenderGraph::RGBuffer meanBuffer, uint64_t contentKey,
                                         std::optional<uint64_t> cameraSkyViewDigest,
                                         Rendering::TextureHandle backdropTex, Rendering::SamplerHandle backdropSampler,
                                         Rendering::BufferHandle paramsBuffer, uint64_t paramsOffset) const
{
    auto* cmd = passCtx.Cmd;
    auto* device = passCtx.GetDevice();
    if (!cmd || !device)
        return;
    auto pipeline = passCtx.GetOrCreatePipelineVariant(renderer.EnsureSkyHorizonMeanId(*device));
    if (!pipeline.IsValid())
        return;
    const auto& slots = renderer.GetBindingSlots().HorizonMean;
    auto descriptorSet = device->CreateDescriptorSet(m_SkyHorizonMeanDSD);
    device->UpdateStorageBufferBinding(descriptorSet, slots.Mean, passCtx.GetBuffer(meanBuffer), 0,
                                       sizeof(Mathematics::Vector4));
    device->UpdateCombinedImageSamplerBinding(descriptorSet, slots.SkyBackdrop, backdropTex, backdropSampler);
    device->UpdateBufferBinding(descriptorSet, slots.Params, paramsBuffer, paramsOffset,
                                sizeof(Rendering::SkyHorizonMeanParamsGPU));
    cmd->SetPipeline(pipeline);
    cmd->BindDescriptorSet(0, descriptorSet, pipeline);
    cmd->Dispatch(1, 1, 1);
    // The key follows the dispatch and a LUT that holds the frame's digest: else the old key stays,
    // so the next frame declares the writer again. The graph records the LUT pass first.
    if (!cameraSkyViewDigest ||
        renderer.SkyViewLutState(Rendering::SkyViewLut::Camera).IsCurrentFor(*cameraSkyViewDigest))
        passCtx.CommitContentKey(meanBuffer, contentKey);
    renderer.CountSkyHorizonMeanDispatch();
}

namespace
{
// True when the sky draw takes its height fog variant: the view's fog is on, the variants were built and
// the view's graph published the ViewParams and HeightFogParams buffers. The record and the request
// ahead both use it.
bool DrawsSkyWithHeightFog(const PostProcessSettings& settings, const Rendering::SkyRenderer& renderer,
                           bool viewParamsPublished, bool heightFogParamsPublished)
{
    return renderer.HasHeightFogPipelines() && viewParamsPublished &&
           HeightFogKeyword(settings, heightFogParamsPublished) != Rendering::MaterialKeyword::None;
}
} // namespace

void SkyRenderNode::RequestPipelinesAhead(const ViewPipelinesAhead& ahead)
{
    // The gates of Declare and DeclareForView. A live view asks after its declare, so the view's published
    // buffers give the draw's height fog variant as the record picks it. A paused view asks before its
    // nodes declare, so it does not ask for the draw: a live frame of the view asks for it.
    IDevice* device = ahead.Services.GetDevice();
    auto* sky = ahead.Services.GetFeature<SkyRenderFeature>();
    if (!device || !sky || !sky->IsInitialized() || !sky->HasActiveSettings())
        return;
    auto& renderer = sky->GetRenderer();
    if (ClassifySkyBackdrop(sky->GetSettings()) == SkyBackdropKind::Atmosphere)
    {
        device->RequestComputePipeline(renderer.EnsureTransmittanceId(*device));
        device->RequestComputePipeline(renderer.EnsureMultiscatterId(*device));
        device->RequestComputePipeline(renderer.EnsureSkyViewLutId(*device));
        device->RequestComputePipeline(renderer.EnsureSkyIrradianceTableId(*device));
    }
    if (DeclaresSkyHorizonMean(ahead.Services, sky->GetSettings()))
        device->RequestComputePipeline(renderer.EnsureSkyHorizonMeanId(*device));
    if (ahead.View.worldPaused)
        return;
    const bool heightFog =
        DrawsSkyWithHeightFog(ahead.Services.GetEffectivePostProcessSettings(ahead.View.id, ahead.View.worldId),
                              renderer, ahead.PublishesBuffer(Names::Res::ViewParams),
                              ahead.PublishesBuffer(Names::Res::HeightFogParams));
    if (const std::optional<Rendering::PipelineFormatKey> key = ahead.SingleColorTargetKey(m_OutputRef))
        device->RequestGraphicsPipeline(renderer.EnsureSkyRenderId(*device, heightFog), *key);
}

SkyRenderNode::SkyHeightFog SkyRenderNode::ResolveSkyHeightFog(ViewDeclare& d, const Rendering::SkyRenderer& renderer)
{
    SkyHeightFog fog{};
    if (HeightFogPassKeyword(d) == Rendering::MaterialKeyword::None || !renderer.HasHeightFogPipelines())
        return fog;
    fog.ViewParams = d.ResolveBuffer(Names::Res::ViewParams);
    fog.Params = d.ResolveBuffer(Names::Res::HeightFogParams);
    if (!DrawsSkyWithHeightFog(d.Services.GetEffectivePostProcessSettings(d.View.id, d.View.worldId), renderer,
                               fog.ViewParams.IsValid(), fog.Params.IsValid()))
        return fog;
    fog.BackdropSampler = d.Services.Textures().GetSampler(Rendering::SamplerPreset::LinearRepeat);
    fog.Active = true;
    return fog;
}

void SkyRenderNode::DeclareForView(ViewDeclare& d)
{
    auto& rs = d.Services;
    auto* skyFeat = rs.GetFeature<SkyRenderFeature>();
    if (!skyFeat || !skyFeat->IsInitialized() || !skyFeat->HasActiveSettings())
    {
        // The name always resolves, so a pass reading the backdrop never declines for want of a
        // sky; its readers learn there is none from their own sky settings check.
        d.PublishTexture(Names::Res::SkyBackdrop,
                         d.Frame.ImportExternalTexture("Sky_Backdrop_Absent",
                                                       rs.Textures().GetDefaultBlackTexture(),
                                                       Rendering::ResourceState::ShaderResource));
        m_ClearColorBackdrop.Declare(d);
        return;
    }
    auto& sky = *skyFeat;
    auto& renderer = sky.GetRenderer();
    EnsureDescriptorSetDescs(renderer);
    const Rendering::ViewId viewId = d.View.id;
    const uint32_t viewKey = static_cast<uint32_t>(viewId);

    const auto& settings = sky.GetSettings();
    const Rendering::TextureHandle skySourceTex = settings.environmentTexture.IsValid()
                                                      ? settings.environmentTexture
                                                      : renderer.GetSkyViewLutTexture();
    // Dedup-by-handle lands these on the frame-scope Declare's ids when the
    // LUT path is active; the HDRI env texture imports fresh as sampled.
    const RenderGraph::RGTexture skySource = d.Frame.ImportExternalTexture(
        "Sky_Backdrop_Source", skySourceTex, Rendering::ResourceState::ShaderResource);
    d.PublishTexture(Names::Res::SkyBackdrop, skySource);
    PatchHeightFogParamsWithSkyHorizonMean(d, viewId, d.ResolveBuffer(Names::Res::HeightFogParams));

    const RenderGraph::RGTexture out = d.ResolveTexture(m_OutputRef);
    // The sky and the stars store their radiance at the frame's pre-exposure P.
    const PipelineBufferBindingRG exposure = ResolveViewExposureHistory(d);
    // The height fog's sky fill, drawn here for a view whose height fog is active: the sky is what
    // the far plane shows, and every surface drawn over it takes its own fog in its own shader.
    const SkyHeightFog fog = ResolveSkyHeightFog(d, renderer);
    const uint32_t starCount = renderer.GetStarInstanceCount(settings.starLimitingMagnitude);
    // The falling stars are the first instances of the stars' draw (sky_stars_billboard.vert).
    const uint32_t instanceCount = FallingStarSlots(settings) + starCount;
    const bool starsUp = out.IsValid() && exposure.IsValid() &&
                         ClassifySkyBackdrop(settings) == SkyBackdropKind::Atmosphere &&
                         settings.nightSkyBlend > 0.0f && starCount > 0 && renderer.GetStarSSBO().IsValid();
    // The stars undo the exposure compensation curve while the view's Auto exposure resolves it.
    const PipelineBufferBindingRG compensation =
        starsUp ? ResolveViewExposureCompensation(d) : PipelineBufferBindingRG{};
    const bool drawsStars = starsUp && compensation.IsValid();
    const bool starsUndoCompensation =
        d.Services.GetEffectivePostProcessSettings(viewId, d.View.worldId).IsAutoExposureActive();
    if (!out.IsValid() || !exposure.IsValid())
        return;

    // AT DECLARATION: the world arm (later in blueprint order) reads this
    // when deciding Clear-vs-Load for its color attach.
    rs.Views().MarkViewSkyBackdropScheduled(viewId);
    const RenderGraph::RGTexture trans = d.Frame.ImportExternalTexture(
        "Sky_Transmittance_LUT", renderer.GetTransmittanceLutTexture(),
        renderer.IsTransmittanceComputed() ? Rendering::ResourceState::ShaderResource
                                           : Rendering::ResourceState::Common);

    // Viewport snapshot at declaration (the old exec's GetTextureSize +
    // fallback chain dies).
    uint32_t vpX = 0, vpY = 0;
    uint32_t vpW = d.RenderWidth, vpH = d.RenderHeight;
    const ViewLetterbox letterbox = rs.Views().GetViewLetterbox(viewId);
    if (letterbox.active)
    {
        vpX = letterbox.x;
        vpY = letterbox.y;
        vpW = letterbox.width;
        vpH = letterbox.height;
    }

    auto* rendererPtr = &renderer;
    auto* skyPtr = &sky;
    auto* rsPtr = &rs;
    d.Frame.AddPass(
        d.PassName().c_str(), Rendering::PassPhase::kSkyRender,
        [&](RenderGraph::RGPassBuilder& p)
        {
            RenderGraph::RGAttachmentOps ops{};
            ops.Load = RenderGraph::RGLoadOp::Clear;
            ops.Store = RenderGraph::RGStoreOp::Store;
            ops.Clear.Color = ColorLinear(0.0f, 0.0f, 0.0f, 1.0f);
            p.AttachColor(0, out, ops);
            // The star billboard's vertex shader samples both LUTs (the sky behind each star and the
            // extinction along it), and the sky-view LUT is baked by compute this frame: the reads must
            // reach the vertex stage, not the fragment stage alone.
            p.Read(skySource, RenderGraph::RGTextureRead::SampledVertex);
            p.Read(trans, RenderGraph::RGTextureRead::SampledVertex);
            p.Read(exposure.Graph, RenderGraph::RGBufferRead::Storage);
            if (fog.Active && fog.Params.Graph.IsValid())
                p.Read(fog.Params.Graph, RenderGraph::RGBufferRead::Uniform);
        },
        [this, rendererPtr, skyPtr, rsPtr, viewId, viewKey, vpX, vpY, vpW, vpH, exposure,
         starsUndoCompensation, fog](RenderGraph::RGContext& passCtx)
        {
            auto* cl = passCtx.Cmd;
            auto* dev = passCtx.GetDevice();
            if (!cl || !dev)
                return;

            Rendering::CameraId cameraId{0};
            for (const auto& v : rsPtr->Views().GetViews())
            {
                if (v.id == viewId)
                {
                    cameraId = v.cameraId;
                    break;
                }
            }
            const auto* camData = rsPtr->Views().FindCameraData(cameraId);
            if (!camData)
            {
                LOG_WARNING("SkyRenderNode: no camera data for viewId={} cameraId={}",
                            (uint32_t)viewId, (uint32_t)cameraId);
                return;
            }

            const CameraVectors camera = ExtractCameraVectors(*camData);
            const float tanHalfFovY = ExtractTanHalfFovY(*camData);
            const float aspect = ExtractAspect(*camData);

            const float vw = static_cast<float>(std::max(vpW, 1u));
            const float vh = static_cast<float>(std::max(vpH, 1u));

            const auto& settings = skyPtr->GetSettings();
            SkyUBOGPU skyUbo{};
            FillSkyUBOFromSettings(settings, skyUbo);
            const Rendering::SkyPlanetEye planetEye =
                Rendering::ResolveSkyPlanetEye(Engine::Renderer::CameraEye(*camData), settings.planet);
            skyUbo.cameraPosition = planetEye.SkyFramePosition;
            skyUbo.eyeRadial = planetEye.Up;
            skyUbo.cameraRight[0] = camera.Right.x;
            skyUbo.cameraRight[1] = camera.Right.y;
            skyUbo.cameraRight[2] = camera.Right.z;
            skyUbo.cameraUp[0] = camera.Up.x;
            skyUbo.cameraUp[1] = camera.Up.y;
            skyUbo.cameraUp[2] = camera.Up.z;
            skyUbo.cameraForward[0] = camera.Forward.x;
            skyUbo.cameraForward[1] = camera.Forward.y;
            skyUbo.cameraForward[2] = camera.Forward.z;
            skyUbo.viewportAspect = (vh > 0.0f) ? (vw / vh) : aspect;
            skyUbo.tanHalfFovY = tanHalfFovY;
            skyUbo.skyRotateAroundZenithRadians =
                (tanHalfFovY <= 0.0f && camData->cameraPos.w > 0.5f) ? 1.0f : 0.0f;
            skyUbo.viewportResolution[0] = vw;
            skyUbo.viewportResolution[1] = vh;
            skyUbo.starsUndoCompensation = starsUndoCompensation ? 1.0f : 0.0f;

            const uint32_t slot = rendererPtr->GetFrameSlot(dev);
            Rendering::BufferHandle bSky = GetOrCreatePerViewSkyUBO(dev, viewKey, slot);
            void* pSky = dev->MapBuffer(bSky);
            if (!pSky)
                return;
            std::memcpy(pSky, &skyUbo, sizeof(skyUbo));
            dev->UnmapBuffer(bSky);

            Rendering::AtmosphereParametersGPU atmo{};
            FillAtmosphereFromSettings(settings, atmo);
            Rendering::BufferHandle bAtmo = rendererPtr->GetRenderAtmoUBO(slot);
            void* pAtmo = dev->MapBuffer(bAtmo);
            if (!pAtmo)
                return;
            std::memcpy(pAtmo, &atmo, sizeof(atmo));
            dev->UnmapBuffer(bAtmo);

            auto pipeVar =
                passCtx.GetOrCreatePipelineVariant(rendererPtr->EnsureSkyRenderId(*dev, fog.Active));
            if (!pipeVar.IsValid())
                return;
            cl->SetPipeline(pipeVar);
            cl->SetViewport(static_cast<float>(vpX), static_cast<float>(vpY), vw, vh);
            cl->SetScissor(vpX, vpY, vpW, vpH);

            const auto& slots = rendererPtr->GetBindingSlots().SkyRender;
            auto ds = dev->CreateDescriptorSet(rendererPtr->GetSkyRenderSetDesc(fog.Active));
            dev->UpdateBufferBinding(ds, slots.Sky, bSky, 0, sizeof(skyUbo));
            dev->UpdateCombinedImageSamplerBinding(
                ds, slots.SkyViewLUT,
                settings.environmentTexture.IsValid() ? settings.environmentTexture
                                                      : rendererPtr->GetSkyViewLutTexture(),
                rendererPtr->GetSkyViewSampler());
            dev->UpdateBufferBinding(ds, slots.Atmos, bAtmo, 0, sizeof(atmo));
            dev->UpdateCombinedImageSamplerBinding(ds, slots.TransLUT,
                                                   rendererPtr->GetTransmittanceLutTexture(),
                                                   rendererPtr->GetLinearSampler());
            dev->UpdateCombinedImageSamplerBinding(ds, slots.MoonFull,
                                                   rendererPtr->EnsureMoonFullTexture(),
                                                   rendererPtr->GetLinearSampler());
            dev->UpdateStorageBufferBinding(ds, slots.Exposure, exposure.Buffer, exposure.Offset,
                                            exposure.Size);
            if (fog.Active)
            {
                dev->UpdateBufferBinding(ds, slots.ViewParams, fog.ViewParams.Buffer, fog.ViewParams.Offset,
                                         fog.ViewParams.Size);
                dev->UpdateBufferBinding(ds, slots.HeightFog, fog.Params.Buffer, fog.Params.Offset, fog.Params.Size);
                dev->UpdateCombinedImageSamplerBinding(
                    ds, slots.HeightFogBackdrop,
                    settings.environmentTexture.IsValid() ? settings.environmentTexture
                                                          : rendererPtr->GetSkyViewLutTexture(),
                    fog.BackdropSampler);
            }

            cl->BindDescriptorSet(0, ds, pipeVar);
            cl->Draw(3, 1);
        });

    if (!drawsStars)
        return;
    const std::string starsPassName = d.PassName() + ".Stars";
    d.Frame.AddPass(
        starsPassName.c_str(), Rendering::PassPhase::kSkyRender,
        [&](RenderGraph::RGPassBuilder& p)
        {
            RenderGraph::RGAttachmentOps colorOps{};
            colorOps.Load = RenderGraph::RGLoadOp::Load;
            colorOps.Store = RenderGraph::RGStoreOp::Store;
            p.AttachColor(0, out, colorOps);
            // The vertex shader reads the sky behind each star and the extinction along it.
            p.Read(skySource, RenderGraph::RGTextureRead::SampledVertex);
            p.Read(trans, RenderGraph::RGTextureRead::SampledVertex);
            p.Read(exposure.Graph, RenderGraph::RGBufferRead::Storage);
            p.Read(compensation.Graph, RenderGraph::RGBufferRead::Storage);
            if (fog.Active && fog.Params.Graph.IsValid())
                p.Read(fog.Params.Graph, RenderGraph::RGBufferRead::Uniform);
        },
        [this, rendererPtr, viewKey, vpX, vpY, vpW, vpH, exposure, compensation, starCount, instanceCount,
         fog](RenderGraph::RGContext& passCtx)
        {
            RecordStars(passCtx, *rendererPtr, viewKey, vpX, vpY, vpW, vpH, exposure, compensation, starCount,
                        instanceCount, fog);
        });
}

// The star billboards, additive into scene colour and the star light: instanceCount quads, the
// falling stars' slots first, then the starCount catalog stars. The sky pass filled this view's sky
// UBO and the atmosphere UBO for this frame slot.
void SkyRenderNode::RecordStars(RenderGraph::RGContext& passCtx, Rendering::SkyRenderer& renderer, uint32_t viewKey,
                                uint32_t vpX, uint32_t vpY, uint32_t vpW, uint32_t vpH,
                                const PipelineBufferBindingRG& exposure,
                                const PipelineBufferBindingRG& compensation, uint32_t starCount,
                                uint32_t instanceCount, const SkyHeightFog& fog)
{
    auto* cl = passCtx.Cmd;
    auto* dev = passCtx.GetDevice();
    if (!cl || !dev)
        return;
    auto* rendererPtr = &renderer;
    const uint32_t slot = rendererPtr->GetFrameSlot(dev);
    const Rendering::BufferHandle bSky = GetOrCreatePerViewSkyUBO(dev, viewKey, slot);
    const Rendering::BufferHandle bAtmo = rendererPtr->GetRenderAtmoUBO(slot);
    cl->SetViewport(static_cast<float>(vpX), static_cast<float>(vpY), static_cast<float>(std::max(vpW, 1u)),
                    static_cast<float>(std::max(vpH, 1u)));
    cl->SetScissor(vpX, vpY, vpW, vpH);
    auto starPipe =
        passCtx.GetOrCreatePipelineVariant(rendererPtr->EnsureStarBillboardId(*dev, fog.Active));
    if (!starPipe.IsValid())
        return;
    cl->SetPipeline(starPipe);
    const auto& starSlots = rendererPtr->GetBindingSlots().StarBillboard;
    auto starDS = dev->CreateDescriptorSet(rendererPtr->GetStarBillboardSetDesc(fog.Active));
    dev->UpdateStorageBufferBinding(starDS, starSlots.Stars, rendererPtr->GetStarSSBO(), 0,
                                    starCount * sizeof(Rendering::StarInstanceGPU));
    dev->UpdateBufferBinding(starDS, starSlots.Sky, bSky, 0, sizeof(SkyUBOGPU));
    dev->UpdateStorageBufferBinding(starDS, starSlots.Exposure, exposure.Buffer,
                                    exposure.Offset, exposure.Size);
    dev->UpdateStorageBufferBinding(starDS, starSlots.Compensation, compensation.Buffer, compensation.Offset,
                                    compensation.Size);
    dev->UpdateCombinedImageSamplerBinding(starDS, starSlots.SkyViewLUT,
                                           rendererPtr->GetSkyViewLutTexture(),
                                           rendererPtr->GetSkyViewSampler());
    dev->UpdateBufferBinding(starDS, starSlots.Atmos, bAtmo, 0, sizeof(Rendering::AtmosphereParametersGPU));
    dev->UpdateCombinedImageSamplerBinding(starDS, starSlots.TransLUT,
                                           rendererPtr->GetTransmittanceLutTexture(),
                                           rendererPtr->GetLinearSampler());
    if (fog.Active)
        dev->UpdateBufferBinding(starDS, starSlots.HeightFog, fog.Params.Buffer, fog.Params.Offset, fog.Params.Size);
    cl->BindDescriptorSet(0, starDS, starPipe);
    cl->Draw(6, instanceCount);
}

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
