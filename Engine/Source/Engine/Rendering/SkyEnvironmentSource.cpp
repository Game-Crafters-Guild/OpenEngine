#include "Engine/Rendering/SkyEnvironmentSource.h"

#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/IrradianceReadbackFeature.h"
#include "Engine/Rendering/SkyBackdrop.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "EnvironmentCubeFaces.h"

#include "Components/Rendering/SkyEnvironment.h" // Components::SkyMode
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/SpecializationConstants.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace GameEngine::Rendering;

namespace
{
constexpr uint32_t kGroup = 8; // convolve compute workgroup edge (matches the .comp files)

static_assert(kEnvironmentCubeFaces.size() == ImageBasedLightingFeature::kNumCaptureFaces);

// CPU mirror of sky_capture_cube.frag's SkyUBO block (set 0, binding 0). std140:
// every vec3 is immediately followed by a float, so each row is exactly 16 bytes.
// Only the prefix the capture shader reads is declared; the upload-ring alloc
// is sized to exactly this block (the AtmosphereUBO rides its own alloc).
struct CaptureSkyUbo
{
    float cameraPositionWS[3]; float exposureEV;
    float cameraRightWS[3];    float pad0;
    float cameraUpWS[3];       float pad1;
    float cameraForwardWS[3];  float pad2;
    float sunDirectionWS[3];   float sunAngularRadius;
    float moonDirectionWS[3];  float moonIntensity;
    float moonAngularRadius;
    float skyRotateAroundZenithRadians;
    float moonUboPad1;
    float moonUboPad2;
    float sunColor[3];         float sunIntensity;
    float timeOfDayHours;      float iblLowerHemisphereDarkness;
    float viewportAspect;      float nightSkyBlend;
    float gradientSkyTop[4];      // .rgb scene-linear; .w >= 0.5 -> bake the gradient sky
    float gradientSkyHorizon[4];
    float gradientSkyBottom[4];
    float bakeEyeUpWS[3];      float bakeEyePad;
};
static_assert(sizeof(CaptureSkyUbo) == 208, "CaptureSkyUbo must match the GLSL std140 layout");
// The cubes are on world axes. `bakeEyeUp` is the unit up of the eye whose sky they hold: the capture
// reads the sky-view LUT on that eye's frame and lights its ground for the world sun as that eye sees it.
void FillCaptureUbo(const SkySettings& s, const Mathematics::Vector3& bakeEyeUp, uint32_t face, CaptureSkyUbo& ubo)
{
    ubo = CaptureSkyUbo{};
    const EnvironmentCubeFaceBasis& f = kEnvironmentCubeFaces[face];
    for (int i = 0; i < 3; ++i)
    {
        ubo.cameraPositionWS[i] = 0.0f;
        ubo.cameraRightWS[i] = f.Right[i];
        ubo.cameraUpWS[i] = f.Up[i];
        ubo.cameraForwardWS[i] = f.Forward[i];
        ubo.sunDirectionWS[i] = s.scatteringSunDir[i];
        ubo.moonDirectionWS[i] = s.moonDirWS[i];
        ubo.bakeEyeUpWS[i] = bakeEyeUp[i];
    }
    ubo.sunColor[0] = s.primarySunColor.r;
    ubo.sunColor[1] = s.primarySunColor.g;
    ubo.sunColor[2] = s.primarySunColor.b;
    ubo.exposureEV = s.exposureEV;
    // Exclude the sun DISK from the IBL capture. The disc-free capture never reads
    // sunAngularRadius (the sky-view LUT it samples already excludes the disk), but
    // keep the field at 0 to document intent: the directional light owns the sun's
    // specular highlight; a baked disc would firefly the low-res prefilter cube.
    ubo.sunAngularRadius = 0.0f;
    ubo.sunIntensity = s.primarySunIntensity;
    ubo.viewportAspect = 1.0f;
    ubo.nightSkyBlend = s.nightSkyBlend; // drives the night-sky composite in the capture
    // Ground occlusion is dynamic EnvData consumed after sampling. Capturing an
    // undarkened environment preserves the sky radiance for surfaces (notably
    // the ocean) that intentionally opt out of ground darkening.
    ubo.iblLowerHemisphereDarkness = 0.0f;
    ubo.moonIntensity = 0.0f;            // the disc-free capture does not sample the moon
    ubo.moonUboPad1 = s.skyboxRotationRadians;
    ubo.moonUboPad2 = s.environmentTexture.IsValid() ? s.hdriIntensity : -1.0f;

    // Gradient sky: bake the same scene-linear gradient the dome shows (HDRI wins if both set).
    const bool gradientMode =
        s.skyMode == static_cast<uint32_t>(Components::SkyMode::Gradient) && !s.environmentTexture.IsValid();
    ubo.gradientSkyTop[0] = s.gradientSkyTopColor.r;
    ubo.gradientSkyTop[1] = s.gradientSkyTopColor.g;
    ubo.gradientSkyTop[2] = s.gradientSkyTopColor.b;
    ubo.gradientSkyHorizon[0] = s.gradientSkyHorizonColor.r;
    ubo.gradientSkyHorizon[1] = s.gradientSkyHorizonColor.g;
    ubo.gradientSkyHorizon[2] = s.gradientSkyHorizonColor.b;
    ubo.gradientSkyBottom[0] = s.gradientSkyBottomColor.r;
    ubo.gradientSkyBottom[1] = s.gradientSkyBottomColor.g;
    ubo.gradientSkyBottom[2] = s.gradientSkyBottomColor.b;
    ubo.gradientSkyTop[3]     = gradientMode ? 1.0f : -1.0f;
    ubo.gradientSkyHorizon[3] = 0.0f;
    ubo.gradientSkyBottom[3]  = 0.0f;
}

// Fills the AtmosphereUBO (ground/night/below-horizon composite inputs + planet
// geometry) the capture composites with. Byte-identical to SkyRenderNode's
// FillAtmosphereFromSettings so the baked sky matches the on-screen sky exactly.
void FillCaptureAtmosphere(const SkySettings& s, AtmosphereParametersGPU& atmo)
{
    SkyRenderer::FillDefaultAtmosphere(atmo, s.planet);
    atmo.groundAlbedo = Mathematics::Vector3(s.groundAlbedo.r, s.groundAlbedo.g, s.groundAlbedo.b);
    atmo.groundNightColor = Mathematics::Vector3(s.groundNightColor.r, s.groundNightColor.g, s.groundNightColor.b);
    atmo.groundHorizonColor = Mathematics::Vector3(s.groundHorizonColor.r, s.groundHorizonColor.g, s.groundHorizonColor.b);
    atmo.groundHorizonNightColor =
        Mathematics::Vector3(s.groundHorizonNightColor.r, s.groundHorizonNightColor.g, s.groundHorizonNightColor.b);
    atmo.nightSkyHorizonColor = Mathematics::Vector3(s.nightSkyHorizonColor.r, s.nightSkyHorizonColor.g, s.nightSkyHorizonColor.b);
    atmo.belowHorizonDarkColor = Mathematics::Vector3(s.belowHorizonDarkColor.r, s.belowHorizonDarkColor.g, s.belowHorizonDarkColor.b);
    atmo.groundBrightness = s.groundBrightness;
    atmo.groundNightColorStd140Pad = 0.0f;
    atmo.groundHorizonColorStd140Pad = 0.0f;
    atmo.nightSkyHorizonColorStd140Pad = 0.0f;
    atmo.groundHorizonDayCosWidth = s.groundHorizonCosWidth;
    atmo.groundHorizonNightCosWidth = s.groundHorizonNightCosWidth;
    atmo.belowHorizonBlendSharpness = s.belowHorizonBlendSharpness;
    atmo.belowHorizonDarkness = s.belowHorizonDarkness;
    atmo.belowHorizonMode = s.belowHorizonMode;
    atmo.groundHazeStrength = s.groundHazeStrength;
}

// The unit up of the sky the cubes hold: the lighting LUT's eye for a sphere's atmosphere, else +Y (a flat
// planet, or a gradient or skybox, which the capture bakes by the world direction).
Mathematics::Vector3 LightingCubeEyeUp(const SkySettings& s, const SkyRenderer& renderer)
{
    const bool eyeFrameSky = s.planet.Spherical && ClassifySkyBackdrop(s) == SkyBackdropKind::Atmosphere;
    return eyeFrameSky ? renderer.LightingBakeEyeUp() : Mathematics::Vector3(0.0f, 1.0f, 0.0f);
}

// Set-0 descriptor layout for the capture graphics pass: SkyUBO (b0), the
// atmospheric sky-view LUT (b1, sampled exactly like sky_render.frag), the
// AtmosphereUBO (b2), and the transmittance LUT (b3). The capture still excludes
// the sun disc; b3 is there for the baked ground bounce, which needs the sun's
// attenuation down to the planet surface. Slot 3 matches sky_render.frag so both
// callers of GE_CompositeGroundFloor read the same LUT from the same binding.
const DescriptorSetLayoutDesc& CaptureDSD()
{
    static const DescriptorSetLayoutDesc d = []() {
        DescriptorSetLayoutDesc x{};
        x.bindings = {
            {0, DescriptorType::UniformBuffer, 1, kShaderStageFragment},
            {1, DescriptorType::CombinedImageSampler, 1, kShaderStageFragment},
            {2, DescriptorType::UniformBuffer, 1, kShaderStageFragment},
            {3, DescriptorType::CombinedImageSampler, 1, kShaderStageFragment},
        };
        x.debugName = "IBL_Capture_Set0";
        return x;
    }();
    return d;
}

// Imports the sky-view LUT the capture samples (SkyRenderer::LightingSkyViewLut). The import lands
// on SkyRenderNode's id for the same texture, by its handle.
RenderGraph::RGTexture ImportLightingSkyViewLut(RenderGraph::RGFrame& frame, const SkyRenderer& renderer)
{
    if (renderer.LightingSkyViewLut() == SkyViewLut::Surface)
        return renderer.ImportSurfaceSkyViewLut(frame);
    const ResourceState state = renderer.SkyViewLutState(SkyViewLut::Camera).IsComputed() ? ResourceState::ShaderResource
                                                                                          : ResourceState::Common;
    return frame.ImportExternalTexture("Sky_View_LUT", renderer.GetSkyViewLutTexture(), state,
                                       SkyRenderer::SkyViewLutFormat(renderer.GetDevice()->PreferredShaderSource()));
}

} // namespace

SkyRenderFeature* SkyEnvironmentSource::GetSky() const
{
    return m_Services ? m_Services->GetFeature<SkyRenderFeature>() : nullptr;
}

bool SkyEnvironmentSource::HasActiveSky() const
{
    auto* sky = GetSky();
    return sky && sky->IsInitialized() && sky->HasActiveSettings();
}

uint64_t SkyEnvironmentSource::MaterializedLutDigest() const
{
    auto* sky = GetSky();
    if (!sky || !sky->IsInitialized())
        return 0;
    const SkyRenderer& renderer = sky->GetRenderer();
    return renderer.SkyViewLutState(renderer.LightingSkyViewLut()).HeldDigest();
}

void SkyEnvironmentSource::SetProbeOverrides(const SkyEnvironmentProbeOverrides& overrides)
{
    SkyEnvironmentProbeOverrides clamped = overrides;
    clamped.Intensity = std::max(0.0f, clamped.Intensity);
    clamped.LowerHemisphereDarkness = Math::Clamp01(clamped.LowerHemisphereDarkness);
    m_ProbeOverrides = clamped;
}

void SkyEnvironmentSource::ClearProbeOverrides()
{
    m_ProbeOverrides.reset();
}

SkySettings SkyEnvironmentSource::GetEffectiveSettings() const
{
    SkySettings settings{};
    if (auto* sky = GetSky(); sky && sky->HasActiveSettings())
        settings = sky->GetSettings();

    if (m_ProbeOverrides)
    {
        settings.iblIntensity = m_ProbeOverrides->Intensity;
        settings.exposureEV += m_ProbeOverrides->ExposureEV;
        settings.skyboxRotationRadians += m_ProbeOverrides->RotationRadians;
        settings.iblLowerHemisphereDarkness = m_ProbeOverrides->LowerHemisphereDarkness;
    }

    return settings;
}

float SkyEnvironmentSource::IblIntensity() const
{
    if (!HasActiveSky())
        return 0.0f;
    return GetEffectiveSettings().iblIntensity;
}

float SkyEnvironmentSource::LowerHemisphereDarkness() const
{
    if (!HasActiveSky())
        return 0.0f;
    return Math::Clamp01(GetEffectiveSettings().iblLowerHemisphereDarkness);
}

EnvironmentSkyLightScale SkyEnvironmentSource::SkyLightScale() const
{
    if (!HasActiveSky())
        return {};
    const SkyRenderFeature& sky = *GetSky();
    const SkySettings& settings = sky.GetSettings();
    if (ClassifySkyBackdrop(settings) != SkyBackdropKind::Atmosphere)
        return {};
    // A flat planet reads the cubes as they baked unless its sky light follows each point's height.
    if (!settings.planet.Spherical && !settings.iblHeightCorrection)
        return {};
    const SkyRenderer& renderer = sky.GetRenderer();
    const SkyIrradianceTable* table = renderer.LandedSkyIrradianceTable();
    if (!table)
        return {};
    // The cubes hold the sky-view LUT's radiance (its sun term is the sun's own source) times the
    // capture's exposure scale (sky_capture_cube.frag).
    const float captureScale = std::exp2(GetEffectiveSettings().exposureEV);
    const float sunScale = settings.sunSourceIntensity * captureScale;
    EnvironmentSkyLightScale scale{};
    scale.PlanetCenterWS = settings.planet.Center - Mathematics::WorldPosition{};
    scale.PlanetRadius = settings.planet.Radius;
    scale.Flat = !settings.planet.Spherical;
    scale.SeaLevelY = static_cast<float>(settings.planet.Center.Y + settings.planet.Radius);
    scale.SunDirectionWS = settings.scatteringSunDir.NormalizeOr(Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    scale.AtmosphereThickness = settings.planet.AtmosphereHeight;
    if (!(scale.AtmosphereThickness > 0.0f))
        return {};
    scale.Irradiance = SkyLightIrradianceTable(*table, ColorLinear(settings.sunSourceColor.r * sunScale,
                                                                   settings.sunSourceColor.g * sunScale,
                                                                   settings.sunSourceColor.b * sunScale));
    scale.CubeFloorLuminance = SkyLightCubeFloorLuminance(scale.Irradiance);
    // Without the sun's light the table is dark: the cubes keep the moon's sky as they baked it.
    if (!(scale.CubeFloorLuminance > 0.0f))
        return {};
    return scale;
}

EnvironmentAmbientGradientTint SkyEnvironmentSource::AmbientGradientTint() const
{
    const SkySettings s = GetEffectiveSettings();
    return {s.ambientTintSky, s.ambientTintEquator, s.ambientTintGround};
}

uint64_t SkyEnvironmentSource::InputDigest() const
{
    if (!HasActiveSky())
        return 0; // sentinel: no active sky -> never a "real" bake
    const SkySettings s = GetEffectiveSettings();

    if (s.environmentTexture.IsValid())
    {
        uint64_t h = 14695981039346656037ull;
        auto mix = [&h](const void* data, size_t bytes) {
            const uint8_t* p = static_cast<const uint8_t*>(data);
            for (size_t i = 0; i < bytes; ++i)
            {
                h ^= p[i];
                h *= 1099511628211ull;
            }
        };

        const uint64_t textureId = static_cast<uint64_t>(s.environmentTexture);
        mix(&textureId, sizeof(textureId));
        mix(&s.hdriIntensity, sizeof(s.hdriIntensity));
        mix(&s.skyboxRotationRadians, sizeof(s.skyboxRotationRadians));
        mix(&s.exposureEV, sizeof(s.exposureEV));
        return h != 0 ? h : 1;
    }

    // FNV-1a over the inputs of the baked sky: the sun, the moon, the atmosphere block, the night
    // blend and the exposure. Animated fields (time, stars, the moon's disc) stay out, so a steady sky
    // bakes once. The LUT's eye reaches the digest through MaterializedLutDigest.
    uint64_t h = GameEngine::Hashing::kFnv1a64OffsetBasis;
    auto mix = [&h](const void* data, size_t bytes) { h = GameEngine::Hashing::Fnv1a64(data, bytes, h); };
    // Gradient sky: the capture bakes ONLY the 3 gradient colors + exposure (its branch reads
    // nothing else), so hash exactly those and stop. Deliberately excludes the sun / atmosphere /
    // LUT below: an animated sun or time-of-day must NOT churn the digest and re-bake a
    // byte-identical gradient cube every frame (gradient mode even hides the ToD toggle). The
    // gradient colors already carry GradientSkyIntensity (the system folds it in), so the mode +
    // three colors + exposure fully determine the baked cube.
    if (s.skyMode == static_cast<uint32_t>(Components::SkyMode::Gradient))
    {
        mix(&s.skyMode, sizeof(s.skyMode));
        mix(&s.gradientSkyTopColor, sizeof(s.gradientSkyTopColor));
        mix(&s.gradientSkyHorizonColor, sizeof(s.gradientSkyHorizonColor));
        mix(&s.gradientSkyBottomColor, sizeof(s.gradientSkyBottomColor));
        mix(&s.exposureEV, sizeof(s.exposureEV));
        return h != 0 ? h : 1;
    }

    mix(&s.scatteringSunDir, sizeof(s.scatteringSunDir));
    mix(&s.primarySunColor, sizeof(s.primarySunColor));
    mix(&s.primarySunIntensity, sizeof(s.primarySunIntensity));

    // The full atmosphere block the LUT + composite consume. Hashing the packed
    // GPU struct covers every ground/night/below-horizon/planet field in one shot
    // and stays in lockstep with what the capture actually uploads.
    AtmosphereParametersGPU atmo{};
    FillCaptureAtmosphere(s, atmo);
    mix(&atmo, sizeof(atmo));

    mix(&s.nightSkyBlend, sizeof(s.nightSkyBlend));
    mix(&s.exposureEV, sizeof(s.exposureEV));
    // showSunDisk is intentionally NOT mixed: the capture always excludes the sun
    // disk, so toggling it would only trigger an identical rebake.

    // Fold in the sky state the sky-view LUT actually CONTAINS: a capture
    // declared on the change frame can sample the not-yet-recomputed LUT (the
    // recompute may land a frame later, or in another window's render stream).
    // The LUT catching up moves this digest and fires the corrective rebake.
    const uint64_t lutDigest = MaterializedLutDigest();
    mix(&lutDigest, sizeof(lutDigest));
    return h != 0 ? h : 1; // never collide with the no-active-sky sentinel
}

bool SkyEnvironmentSource::EnsurePipelines(IDevice& device,
                                           const ImageBasedLightingFeature& feature)
{
    const uint32_t captureResolution = feature.GetEnvCaptureSize();
    const uint32_t prefilterMipCount = feature.GetPrefilterMipCount();
    if (m_PipelinesReady &&
        m_PipelineCaptureResolution == captureResolution &&
        m_PipelinePrefilterMipCount == prefilterMipCount)
        return true;

    std::vector<uint8_t> vs = Utils::LoadShaderFile("Shaders/fullscreen_noinput.vert.spv");
    std::vector<uint8_t> fsCube = Utils::LoadShaderFile("Shaders/sky_capture_cube.frag.spv");
    std::vector<uint8_t> csDownsample = Utils::LoadShaderFile("Shaders/sky_env_mip_downsample.comp.spv");
    std::vector<uint8_t> csDiffuse = Utils::LoadShaderFile("Shaders/sky_diffuse_convolve.comp.spv");
    std::vector<uint8_t> csSpecular = Utils::LoadShaderFile("Shaders/sky_specular_prefilter.comp.spv");
    if (vs.empty() || fsCube.empty() || csDownsample.empty() || csDiffuse.empty() || csSpecular.empty())
    {
        static bool warned = false;
        if (!warned)
        {
            warned = true;
            Logger::Log::Warning("SkyEnvironmentSource: missing bake shader SPIR-V; IBL will keep the ambient fallback");
        }
        return false;
    }

    const DescriptorSetLayoutId captureLayout = device.InternDescriptorSetLayout(CaptureDSD());
    const DescriptorSetLayoutId convolveLayout = device.InternDescriptorSetLayout(ImageBasedLightingFeature::ConvolveSet0());

    GraphicsPipelineDesc gd{};
    gd.Kind = GraphicsPipelineKind::VertexFragment;
    gd.VertexShader = std::make_shared<const std::vector<uint8_t>>(std::move(vs));
    gd.PixelShader = std::make_shared<const std::vector<uint8_t>>(std::move(fsCube));
    gd.DescriptorSetLayouts.push_back(captureLayout);
    gd.Rasterization.cullMode = CullModeFlagBits::None;
    gd.DepthStencil.depthTestEnable = false;
    gd.DepthStencil.depthWriteEnable = false;
    DynamicStateInfo dyn{};
    dyn.states = {DynamicState::Viewport, DynamicState::Scissor};
    gd.DynamicState = dyn;
    gd.DebugName = "IBL_SkyCapture";
    m_CapturePipelineId = device.InternGraphicsPipeline(gd);

    // Env-cube box-downsample: same set-0 layout as the convolves (samplerCube +
    // storage image). The source mip is selected by binding a single-mip view —
    // no push constants.
    ComputePipelineDesc md{};
    md.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(csDownsample));
    md.DescriptorSetLayouts.push_back(convolveLayout);
    md.DebugName = "IBL_EnvMipDownsample";
    m_MipDownsamplePipelineId = device.InternComputePipeline(md);

    ComputePipelineDesc dd{};
    dd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(csDiffuse));
    dd.DescriptorSetLayouts.push_back(convolveLayout);
    dd.DebugName = "IBL_DiffuseConvolve";
    SpecializationConstants diffuseSpecConstants;
    diffuseSpecConstants.AddConstant<uint32_t>(0u, captureResolution);
    dd.Specialization = std::move(diffuseSpecConstants);
    m_DiffusePipelineId = device.InternComputePipeline(dd);

    ComputePipelineDesc sd{};
    sd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(csSpecular));
    sd.DescriptorSetLayouts.push_back(convolveLayout);
    sd.DebugName = "IBL_SpecularPrefilter";
    // Single-source the prefilter base size + mip count: the shader reads these as
    // spec constants 0/1 for its roughness->mip mapping, so the C++ constants here
    // and the dispatch loop can never drift from the GLSL.
    SpecializationConstants specConstants;
    specConstants.AddConstant<uint32_t>(0u, feature.GetPrefilterSize());
    specConstants.AddConstant<uint32_t>(1u, prefilterMipCount);
    sd.Specialization = std::move(specConstants);
    m_SpecularPipelineId = device.InternComputePipeline(sd);

    m_PipelinesReady = m_CapturePipelineId.IsValid() && m_MipDownsamplePipelineId.IsValid() &&
                       m_DiffusePipelineId.IsValid() && m_SpecularPipelineId.IsValid();
    if (m_PipelinesReady)
    {
        m_PipelineCaptureResolution = captureResolution;
        m_PipelinePrefilterMipCount = prefilterMipCount;
    }
    return m_PipelinesReady;
}

SkyEnvironmentSource::CaptureFaceUploads SkyEnvironmentSource::AllocCaptureFaceUploads(
    RenderGraph::RGFrame& frame, uint32_t face, const Mathematics::Vector3& eyeUp) const
{
    CaptureFaceUploads out{};
    auto* sky = GetSky();
    if (!sky || !sky->HasActiveSettings())
        return out;
    const SkySettings settings = GetEffectiveSettings();

    auto skyAlloc = frame.AllocUpload<CaptureSkyUbo>();
    auto atmoAlloc = frame.AllocUpload<AtmosphereParametersGPU>();
    if (!skyAlloc.Valid() || !atmoAlloc.Valid())
        return out;
    FillCaptureUbo(settings, eyeUp, face, *skyAlloc.Ptr);
    FillCaptureAtmosphere(settings, *atmoAlloc.Ptr);

    out.SkyBuffer = skyAlloc.Buffer;
    out.SkyOffset = skyAlloc.Offset;
    out.AtmoBuffer = atmoAlloc.Buffer;
    out.AtmoOffset = atmoAlloc.Offset;
    return out;
}

void SkyEnvironmentSource::RecordCaptureFace(RenderGraph::RGContext& ctx,
                                             ImageBasedLightingFeature& feature,
                                             const CaptureFaceUploads& uploads,
                                             RenderGraph::RGTexture skyViewLut) const
{
    auto* cl = ctx.Cmd;
    auto* dev = ctx.GetDevice();
    if (!cl || !dev)
        return;
    auto* sky = GetSky();
    if (!sky || !sky->HasActiveSettings())
        return;

    PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_CapturePipelineId);
    if (!pipe.IsValid())
        return;
    cl->SetPipeline(pipe);

    const float size = static_cast<float>(feature.GetEnvCaptureSize());
    cl->SetViewport(0.0f, 0.0f, size, size);
    cl->SetScissor(0, 0, static_cast<int>(feature.GetEnvCaptureSize()),
                   static_cast<int>(feature.GetEnvCaptureSize()));

    const SkySettings settings = GetEffectiveSettings();
    SkyRenderer& renderer = sky->GetRenderer();

    // The UBO contents were written into the frame upload ring at declaration
    // (AllocCaptureFaceUploads); only the binds happen here.
    if (!uploads.Valid())
        return;

    DescriptorSetDesc dsd{};
    dsd.layout = CaptureDSD();
    dsd.transient = true;
    dsd.debugName = "IBL_Capture_DS0";
    DescriptorSetHandle ds = dev->CreateDescriptorSet(dsd);
    dev->UpdateBufferBinding(ds, 0, uploads.SkyBuffer, uploads.SkyOffset, sizeof(CaptureSkyUbo));
    // The source texture is either the active HDRI skybox or the atmospheric sky-view
    // LUT over the ground under the camera. The capture shader uses the same HDRI
    // lat-long path as the on-screen sky when an environment texture is present.
    const TextureHandle skySourceTexture = settings.environmentTexture.IsValid()
        ? settings.environmentTexture
        : ctx.GetTexture(skyViewLut);
    dev->UpdateCombinedImageSamplerBinding(ds, 1, skySourceTexture, renderer.GetSkyViewSampler());
    dev->UpdateBufferBinding(ds, 2, uploads.AtmoBuffer, uploads.AtmoOffset,
                             sizeof(AtmosphereParametersGPU));
    // Same texture AND same sampler the on-screen sky binds for this LUT — a sampler
    // mismatch here would show up as the baked bounce disagreeing with the visible
    // ground, which is exactly the divergence GE_CompositeGroundFloor exists to prevent.
    dev->UpdateCombinedImageSamplerBinding(ds, 3, renderer.GetTransmittanceLutTexture(),
                                           renderer.GetLinearSampler());
    cl->BindDescriptorSet(0, ds, pipe);
    cl->Draw(3, 1);
}

void SkyEnvironmentSource::RecordMipDownsample(RenderGraph::RGContext& ctx,
                                               ImageBasedLightingFeature& feature,
                                               uint32_t dstMip) const
{
    auto* cl = ctx.Cmd;
    auto* dev = ctx.GetDevice();
    if (!cl || !dev || dstMip == 0)
        return;

    TextureViewHandle store = feature.GetEnvCaptureStoreView(dstMip);
    // Single-mip source view: the sampled descriptor's claim must cover ONLY
    // the RG-declared Read(mip dstMip-1) — the whole-chain view would claim
    // ShaderReadOnly for the GENERAL-resident destination mip too (VUID-00344).
    TextureViewHandle source = feature.GetEnvCaptureMipSampleView(dstMip - 1);
    if (!store.IsValid() || !source.IsValid())
        return;

    PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_MipDownsamplePipelineId);
    if (!pipe.IsValid())
        return;
    cl->SetPipeline(pipe);

    DescriptorSetDesc dsd{};
    dsd.layout = ImageBasedLightingFeature::ConvolveSet0();
    dsd.transient = true;
    dsd.debugName = "IBL_EnvMipDownsample_DS0";
    DescriptorSetHandle ds = dev->CreateDescriptorSet(dsd);
    dev->UpdateCombinedImageSamplerBinding(ds, 0, source, feature.GetCubeSampler());
    dev->UpdateStorageImageBinding(ds, 1, store);
    cl->BindDescriptorSet(0, ds, pipe);

    const uint32_t size = feature.GetEnvCaptureSize() >> dstMip;
    const uint32_t g = ((size > 0 ? size : 1u) + kGroup - 1) / kGroup;
    cl->Dispatch(g, g, ImageBasedLightingFeature::kNumCaptureFaces);
}

void SkyEnvironmentSource::RecordDiffuseConvolve(RenderGraph::RGContext& ctx,
                                                 ImageBasedLightingFeature& feature) const
{
    auto* cl = ctx.Cmd;
    auto* dev = ctx.GetDevice();
    if (!cl || !dev)
        return;

    PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_DiffusePipelineId);
    if (!pipe.IsValid())
        return;
    cl->SetPipeline(pipe);

    DescriptorSetDesc dsd{};
    dsd.layout = ImageBasedLightingFeature::ConvolveSet0();
    dsd.transient = true;
    dsd.debugName = "IBL_DiffuseConvolve_DS0";
    DescriptorSetHandle ds = dev->CreateDescriptorSet(dsd);
    dev->UpdateCombinedImageSamplerBinding(ds, 0, feature.GetEnvCaptureCubeView(), feature.GetCubeSampler());
    dev->UpdateStorageImageBinding(ds, 1, feature.GetIrradianceStoreView());
    cl->BindDescriptorSet(0, ds, pipe);

    const uint32_t g = (ImageBasedLightingFeature::kIrradianceSize + kGroup - 1) / kGroup;
    cl->Dispatch(g, g, ImageBasedLightingFeature::kNumCaptureFaces);
}

void SkyEnvironmentSource::RecordSpecularPrefilter(RenderGraph::RGContext& ctx,
                                                   ImageBasedLightingFeature& feature,
                                                   uint64_t bakedDigest, SkyViewLut bakedLut,
                                                   uint64_t bakedLutDigest) const
{
    auto* cl = ctx.Cmd;
    auto* dev = ctx.GetDevice();
    if (!cl || !dev)
        return;

    PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_SpecularPipelineId);
    if (!pipe.IsValid())
        return;
    cl->SetPipeline(pipe);

    // One dispatch per mip; the shader derives roughness from the bound mip's
    // dimension, so each mip binds its own View2DArray storage view.
    for (uint32_t mip = 0; mip < feature.GetPrefilterMipCount(); ++mip)
    {
        TextureViewHandle store = feature.GetPrefilterStoreView(mip);
        if (!store.IsValid())
            continue;

        DescriptorSetDesc dsd{};
        dsd.layout = ImageBasedLightingFeature::ConvolveSet0();
        dsd.transient = true;
        dsd.debugName = "IBL_SpecularPrefilter_DS0";
        DescriptorSetHandle ds = dev->CreateDescriptorSet(dsd);
        dev->UpdateCombinedImageSamplerBinding(ds, 0, feature.GetEnvCaptureCubeView(), feature.GetCubeSampler());
        dev->UpdateStorageImageBinding(ds, 1, store);
        cl->BindDescriptorSet(0, ds, pipe);

        const uint32_t size = feature.GetPrefilterSize() >> mip;
        const uint32_t g = (size + kGroup - 1) / kGroup;
        cl->Dispatch(g, g, ImageBasedLightingFeature::kNumCaptureFaces);
    }

    // Record the digest the bake was declared for, so a still sky does not bake again. A LUT pass that was declared
    // and did not record leaves the faces sampling an old LUT: record 0, so the next bake the throttle allows runs.
    const SkyRenderFeature* sky = GetSky();
    const bool lutCurrent = sky && sky->GetRenderer().SkyViewLutState(bakedLut).ComputedDigest() == bakedLutDigest;
    feature.SetLastBakedDigest(lutCurrent ? bakedDigest : 0);
    feature.MarkBaked();
}

bool SkyEnvironmentSource::ScheduleCaptureFacesOnly(const EnvironmentBakeContext& ctx,
                                                    const char* passPrefix,
                                                    int32_t phase, uint32_t faceFilter)
{
    if (!ctx.Frame || !ctx.Feature || !m_Services)
        return false;
    auto* device = m_Services->GetDevice();
    if (!device || !EnsurePipelines(*device, *ctx.Feature) || !HasActiveSky())
        return false;

    RenderGraph::RGFrame& frame = *ctx.Frame;
    ImageBasedLightingFeature& feature = *ctx.Feature;
    const SkyEnvironmentSource* self = this;
    const char* prefix = (passPrefix && passPrefix[0] != '\0') ? passPrefix : "IBLGen.SkyCaptureOnly";

    const RenderGraph::RGTexture envCube = frame.ImportExternalTexture(
        "IBL_EnvCapture", feature.GetEnvCaptureTex(), ResourceState::ShaderResource,
        TextureFormat::R16G16B16A16_FLOAT, feature.GetEnvCaptureMipCount(),
        ImageBasedLightingFeature::kNumCaptureFaces);
    const RenderGraph::RGTexture skyView = ImportLightingSkyViewLut(frame, GetSky()->GetRenderer());
    const Mathematics::Vector3 eyeUp = LightingCubeEyeUp(GetSky()->GetSettings(), GetSky()->GetRenderer());
    // The capture's ground bounce samples the transmittance LUT. Dedup-by-handle lands
    // this on SkyRenderNode's id, so RG orders the captures after the transmittance
    // compute and inserts the StorageWrite->SampledRead barrier when it is recomputed.
    const RenderGraph::RGTexture transLut = frame.ImportExternalTexture(
        "Sky_Transmittance_LUT", GetSky()->GetRenderer().GetTransmittanceLutTexture(),
        ResourceState::ShaderResource);

    for (uint32_t face = 0; face < ImageBasedLightingFeature::kNumCaptureFaces; ++face)
    {
        if (faceFilter != UINT32_MAX && face != faceFilter)
            continue;
        const std::string name = std::string(prefix) + ".Face" + std::to_string(face);
        frame.AddPass(
            name.c_str(), phase,
            [envCube, skyView, transLut, face](RenderGraph::RGPassBuilder& p) {
                RenderGraph::RGAttachmentOps ops{};
                ops.Load = RenderGraph::RGLoadOp::Clear;
                ops.Store = RenderGraph::RGStoreOp::Store;
                ops.Clear.Color = ColorLinear(0.0f, 0.0f, 0.0f, 1.0f);
                RenderGraph::RGRange layer = RenderGraph::RGRange::All();
                layer.BaseMip = 0;
                layer.MipCount = 1;
                layer.BaseLayer = face;
                layer.LayerCount = 1;
                p.AttachColor(0, envCube, ops, layer);
                p.Read(skyView, RenderGraph::RGTextureRead::Sampled);
                p.Read(transLut, RenderGraph::RGTextureRead::Sampled);
                p.PreventCulling();
            },
            [self, feature = &feature, skyView,
             uploads = self->AllocCaptureFaceUploads(frame, face, eyeUp)](RenderGraph::RGContext& c) {
                self->RecordCaptureFace(c, *feature, uploads, skyView);
            });
    }

    return true;
}

void SkyEnvironmentSource::ScheduleBake(const EnvironmentBakeContext& ctx)
{
    if (!ctx.Frame || !ctx.Feature || !m_Services)
        return;
    auto* device = m_Services->GetDevice();
    if (!device || !EnsurePipelines(*device, *ctx.Feature))
        return;

    // Tick every frame the bake declaration runs so the throttle below can cap the
    // rebake rate during animated time-of-day (the digest changes every frame then).
    ctx.Feature->TickFramesSinceBake();

    // Shared gate AT DECLARATION (the activation-predicate's immediate-mode form):
    // re-bake only when the sky changed (a steady sky bakes once). Not declaring
    // is not running — RG culls the absent passes for free.
    if (!HasActiveSky())
        return;
    // Hash the bake inputs once per frame and reuse the value for the dirty gate and the
    // latched bakedDigest below -- InputDigest() re-evaluates the whole atmosphere block,
    // so computing it twice in one Declare is wasted work.
    const uint64_t digest = InputDigest();
    auto* irradianceReadback = m_Services->GetFeature<IrradianceReadbackFeature>();
    if (digest == ctx.Feature->GetLastBakedDigest())
    {
        // A steady sky does not bake again, so a readback that arrives after the last bake
        // copies the cube as it rests, once.
        if (irradianceReadback)
            irradianceReadback->DeclareRestingCopy(*device, *ctx.Frame, *ctx.Feature);
        return;
    }

    // The sky changed. During an animated day/night cycle the digest shifts every
    // frame (sub-degree sun drift + slowly-moving day-key colors), but the 20-pass
    // IBL bake is low-frequency ambient -- redoing it every frame is wasteful and a
    // few frames of lag is imperceptible. Cap to one rebake per interval; a static
    // sky's edit bakes at once (the counter is already saturated).
    if (ctx.Feature->GetFramesSinceBake() < ImageBasedLightingFeature::kIblRebakeIntervalFrames)
        return;

    RenderGraph::RGFrame& frame = *ctx.Frame;
    ImageBasedLightingFeature& feature = *ctx.Feature;
    const SkyEnvironmentSource* self = this;
    // The digest VALUE the bake is scheduled for (computed once above); the specular tail
    // latches exactly this (the exec runs in Execute(), after declaration — re-reading
    // InputDigest() there would re-evaluate live SkySettings).
    const uint64_t bakedDigest = digest;
    // The cubes, their height and their up are read here once and travel together: the face captures
    // read the sky on this up's frame. The eye is published here, so the environment block and the fog
    // that this frame writes after the declaration carry the eye of the cubes that this frame bakes.
    const SkyRenderer& renderer = GetSky()->GetRenderer();
    const Mathematics::Vector3 bakedEyeUp = LightingCubeEyeUp(GetSky()->GetSettings(), renderer);
    feature.SetSkyBakeEye(bakedEyeUp, renderer.LightingBakeEyeAltitude());
    const SkyViewLut bakedLut = renderer.LightingSkyViewLut();
    const uint64_t bakedLutDigest = renderer.SkyViewLutState(bakedLut).HeldDigest();

    // Import each feature-owned cube ONCE per frame (dedup-by-handle fuses these
    // with the world-pass imports). Six layers / RGBA16F so per-face AttachColor
    // and the cross-face StorageWrite->Sampled barriers transition the right
    // subresources. The env cube rests at ShaderResource between bakes (the
    // convolves leave it Sampled); the per-face Clear establishes ColorAttachment.
    const RenderGraph::RGTexture envCube = frame.ImportExternalTexture(
        "IBL_EnvCapture", feature.GetEnvCaptureTex(), ResourceState::ShaderResource,
        TextureFormat::R16G16B16A16_FLOAT, feature.GetEnvCaptureMipCount(),
        ImageBasedLightingFeature::kNumCaptureFaces);
    const RenderGraph::RGTexture irrCube = frame.ImportExternalTexture(
        "IBL_Irradiance", feature.GetIrradianceCube(), ResourceState::ShaderResource,
        TextureFormat::R16G16B16A16_FLOAT, 1, ImageBasedLightingFeature::kNumCaptureFaces);
    const RenderGraph::RGTexture prefCube = frame.ImportExternalTexture(
        "IBL_Prefilter", feature.GetPrefilterCube(), ResourceState::ShaderResource,
        TextureFormat::R16G16B16A16_FLOAT, feature.GetPrefilterMipCount(),
        ImageBasedLightingFeature::kNumCaptureFaces);

    // The import lands on SkyRenderNode's id for the same LUT, so the render graph orders the
    // face captures after the LUT's compute and places the barrier between them.
    const RenderGraph::RGTexture skyView = ImportLightingSkyViewLut(frame, GetSky()->GetRenderer());
    // Same dedup-by-handle reasoning as the sky-view LUT above: the capture's ground
    // bounce samples the transmittance LUT, so declaring the read orders these passes
    // after the transmittance compute and inserts its barrier.
    const RenderGraph::RGTexture transLut = frame.ImportExternalTexture(
        "Sky_Transmittance_LUT", GetSky()->GetRenderer().GetTransmittanceLutTexture(),
        ResourceState::ShaderResource);

    // Six sky face captures (one graphics pass per cube layer). Each samples the
    // atmospheric sky-view LUT + composites ground/night, clears + writes only its
    // own layer; no whole-cube init pass — RG derives the per-layer
    // Undefined->ColorAttachment transition from the first Clear.
    for (uint32_t face = 0; face < ImageBasedLightingFeature::kNumCaptureFaces; ++face)
    {
        const std::string name = "IBLGen.SkyCapture.Face" + std::to_string(face);
        frame.AddPass(
            name.c_str(), PassPhase::kEarlySetup,
            [envCube, skyView, transLut, face](RenderGraph::RGPassBuilder& p) {
                RenderGraph::RGAttachmentOps ops{};
                ops.Load = RenderGraph::RGLoadOp::Clear;
                ops.Store = RenderGraph::RGStoreOp::Store;
                ops.Clear.Color = ColorLinear(0.0f, 0.0f, 0.0f, 1.0f);
                // Attach exactly mip 0 of this face: the capture renders the base
                // mip only (the downsample fills 1..N-1). The cube now carries a
                // full mip chain, so MipCount must be 1 — a color attachment view
                // is a single level (a kRemaining MipCount would bind all mips).
                RenderGraph::RGRange layer = RenderGraph::RGRange::All();
                layer.BaseMip = 0;
                layer.MipCount = 1;
                layer.BaseLayer = face;
                layer.LayerCount = 1;
                p.AttachColor(0, envCube, ops, layer);
                // Sampling the atmospheric sky-view LUT: orders this capture after the
                // sky-view compute + inserts the StorageWrite->SampledRead barrier.
                p.Read(skyView, RenderGraph::RGTextureRead::Sampled);
                p.Read(transLut, RenderGraph::RGTextureRead::Sampled);
                // The env cube has NO world-side reader (only the convolves sample
                // it), so its producers have no in-graph consumer to anchor cull.
                p.PreventCulling();
            },
            [self, feature = &feature, skyView,
             uploads = self->AllocCaptureFaceUploads(frame, face, bakedEyeUp)](RenderGraph::RGContext& c) {
                self->RecordCaptureFace(c, *feature, uploads, skyView);
            });
    }

    // Env-cube mip chain: box-downsample mip N from mip N-1 (one compute pass per
    // mip, N = 1 .. feature.GetEnvCaptureMipCount()-1). Per-mip subresource tracking orders
    // these after the face captures (which write mip 0) and before the convolves:
    // each pass Reads mip N-1 (Sampled) and Writes mip N (Storage) of the SAME cube,
    // so RG inserts the Write(mip 0)->Read(mip 0), then chained per-mip barriers,
    // and the convolves' whole-resource Read sees the finished pre-blurred chain.
    for (uint32_t mip = 1; mip < feature.GetEnvCaptureMipCount(); ++mip)
    {
        const std::string name = "IBLGen.EnvMipDownsample.Mip" + std::to_string(mip);
        frame.AddComputePass(
            name.c_str(), PassPhase::kEarlySetup,
            [envCube, mip](RenderGraph::RGPassBuilder& p) {
                RenderGraph::RGRange srcRange = RenderGraph::RGRange::All();
                srcRange.BaseMip = mip - 1;
                srcRange.MipCount = 1;
                RenderGraph::RGRange dstRange = RenderGraph::RGRange::All();
                dstRange.BaseMip = mip;
                dstRange.MipCount = 1;
                p.Read(envCube, RenderGraph::RGTextureRead::Sampled, srcRange);
                p.Write(envCube, RenderGraph::RGTextureWrite::Storage, dstRange);
                p.PreventCulling();
            },
            [self, feature = &feature, mip](RenderGraph::RGContext& c) {
                self->RecordMipDownsample(c, *feature, mip);
            });
    }

    // Diffuse irradiance convolution (env cube -> irradiance cube).
    frame.AddComputePass(
        "IBLGen.DiffuseConvolve", PassPhase::kEarlySetup,
        [envCube, irrCube](RenderGraph::RGPassBuilder& p) {
            p.Read(envCube, RenderGraph::RGTextureRead::Sampled);
            p.Write(irrCube, RenderGraph::RGTextureWrite::Storage);
            p.PreventCulling();
        },
        [self, feature = &feature](RenderGraph::RGContext& c) {
            self->RecordDiffuseConvolve(c, *feature);
        });
    if (irradianceReadback)
        irradianceReadback->DeclareCopy(*device, frame, irrCube, ImageBasedLightingFeature::kIrradianceSize,
                                        bakedEyeUp, bakedDigest);

    // GGX specular prefilter (env cube -> prefilter cube mip chain). One pass; the
    // per-mip loop runs INSIDE exec, binding the feature's per-mip storage views.
    // The whole-resource Write is hazard-correct: the only read here is envCube (a
    // different physical), so the per-mip writes never self-hazard.
    frame.AddComputePass(
        "IBLGen.SpecularPrefilter", PassPhase::kEarlySetup,
        [envCube, prefCube](RenderGraph::RGPassBuilder& p) {
            p.Read(envCube, RenderGraph::RGTextureRead::Sampled);
            p.Write(prefCube, RenderGraph::RGTextureWrite::Storage);
            p.PreventCulling();
        },
        [self, feature = &feature, bakedDigest, bakedLut, bakedLutDigest](RenderGraph::RGContext& c) {
            self->RecordSpecularPrefilter(c, *feature, bakedDigest, bakedLut, bakedLutDigest);
        });

    // Resting-state contract: the convolves leave both cubes GENERAL on the
    // compute queue, and every import claims ResourceState::ShaderResource (the
    // ones above and the world pass's). The export contract restores
    // ShaderReadOnly at frame end — the sentinel transition records on the
    // queue that last touched the cubes, with derived submission edges — so the
    // claim stays TRUE on bake-only/empty-view frames. The graph-authoritative
    // oldLayout rule records import claims verbatim: a false claim parks the
    // cubes in GENERAL under sampling (VUID-09600 startup storm). The env cube
    // needs no contract (the convolves' sampled reads already leave it
    // ShaderReadOnly).
    frame.MarkOutput(irrCube, RenderGraph::RGImageLayout::ShaderReadOnly);
    frame.MarkOutput(prefCube, RenderGraph::RGImageLayout::ShaderReadOnly);
}

} // namespace Engine::Renderer
} // namespace GameEngine
