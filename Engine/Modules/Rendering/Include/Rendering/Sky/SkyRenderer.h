#pragma once

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGReadbackRing.h"
#include "Rendering/Sky/SkyIrradianceTable.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SkySystem.h"
#include "Rendering/Sky/StarCatalog.h"
#include "Rendering/Sky/SkyViewLutDigestState.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>

namespace GameEngine::Rendering::RenderGraph
{
class RGFrame;
struct RGBuffer;
struct RGTexture;
} // namespace GameEngine::Rendering::RenderGraph

namespace GameEngine::Image
{
template <typename Sample>
struct PixelImage;
using Image8 = PixelImage<uint8_t>;
} // namespace GameEngine::Image

namespace GameEngine
{
namespace Rendering
{

struct AtmosphereParametersGPU
{
    float planetRadius;
    float atmosphereRadius;
    float rayleighScaleHeight;
    float mieScaleHeight;
    Mathematics::Vector3 betaRayleigh;
    float pad0;
    Mathematics::Vector3 betaMie;
    float pad1;
    Mathematics::Vector3 groundAlbedo;
    float groundBrightness;
    Mathematics::Vector3 groundNightColor;
    float groundNightColorStd140Pad;
    Mathematics::Vector3 groundHorizonColor;
    float groundHorizonColorStd140Pad;
    Mathematics::Vector3 groundHorizonNightColor;
    // std140 gives every vec3 a full 16-byte slot, so a bare pad must follow each
    // vec3 that is itself followed by another vec3. Omitting this one skewed every
    // field below it by 4 bytes versus the shader's layout.
    float groundHorizonNightColorStd140Pad;
    Mathematics::Vector3 nightSkyHorizonColor;
    float nightSkyHorizonColorStd140Pad;
    float groundHorizonDayCosWidth;
    float groundHorizonNightCosWidth;
    float belowHorizonBlendSharpness;
    float belowHorizonDarkness;
    Mathematics::Vector2 belowHorizonDarkPadding;
    // vec3 belowHorizonDarkColor needs a 16-byte boundary; std140 inserts 24 bytes
    // of padding after belowHorizonDarkPadding to reach offset 176.
    float belowHorizonDarkColorStd140PrePad[6];
    Mathematics::Vector3 belowHorizonDarkColor;
    // Trailing scalar packs into belowHorizonDarkColor's 16-byte slot at offset 188.
    uint32_t belowHorizonMode;
    // PlanetGround aerial-perspective haze strength on its own std140 row at 192.
    float groundHazeStrength;
    // std140 pads groundHazeStrength to mieAbsorption at 208; GLSL leaves the pad implicit.
    float groundHazeStrengthPad[3];
    // Aerosol absorption per metre at sea level (Mie extinction = betaMie + mieAbsorption), on the
    // Mie density profile.
    Mathematics::Vector3 mieAbsorption;
    // Ozone layer: a tent of density 1 at ozoneCenterHeight falling linearly to 0 at
    // ozoneCenterHeight +- ozoneHalfWidth (metres). It absorbs and does not scatter.
    float ozoneCenterHeight;
    Mathematics::Vector3 ozoneAbsorption;
    float ozoneHalfWidth;
    // The planet's center in world space (SkyPlanet::Center): every per-eye sky pass measures the
    // eye's up and altitude from it.
    Mathematics::Vector3 planetCenter;
    float planetCenterStd140Pad;
};

static_assert(sizeof(AtmosphereParametersGPU) == 256,
              "AtmosphereParametersGPU must match GLSL AtmosphereUBO std140 layout");
static_assert(offsetof(AtmosphereParametersGPU, groundNightColor) == 64, "AtmosphereUBO groundNightColor offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, groundHorizonColor) == 80, "AtmosphereUBO groundHorizonColor offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, groundHorizonNightColor) == 96, "AtmosphereUBO groundHorizonNightColor offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, nightSkyHorizonColor) == 112, "AtmosphereUBO nightSkyHorizonColor offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, nightSkyHorizonColorStd140Pad) == 124, "AtmosphereUBO nightSkyHorizonColorStd140Pad offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, groundHorizonDayCosWidth) == 128, "AtmosphereUBO groundHorizonDayCosWidth offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, groundHorizonNightCosWidth) == 132, "AtmosphereUBO groundHorizonNightCosWidth offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, belowHorizonBlendSharpness) == 136, "AtmosphereUBO belowHorizonBlendSharpness offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, belowHorizonDarkness) == 140, "AtmosphereUBO belowHorizonDarkness offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, belowHorizonDarkPadding) == 144, "AtmosphereUBO belowHorizonDarkPadding offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, belowHorizonDarkColorStd140PrePad) == 152,
              "AtmosphereUBO belowHorizonDarkColorStd140PrePad offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, belowHorizonDarkColor) == 176, "AtmosphereUBO belowHorizonDarkColor offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, belowHorizonMode) == 188, "AtmosphereUBO belowHorizonMode offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, groundHazeStrength) == 192, "AtmosphereUBO groundHazeStrength offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, mieAbsorption) == 208, "AtmosphereUBO mieAbsorption offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, ozoneCenterHeight) == 220, "AtmosphereUBO ozoneCenterHeight offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, ozoneAbsorption) == 224, "AtmosphereUBO ozoneAbsorption offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, ozoneHalfWidth) == 236, "AtmosphereUBO ozoneHalfWidth offset mismatch");
static_assert(offsetof(AtmosphereParametersGPU, planetCenter) == 240, "AtmosphereUBO planetCenter offset mismatch");

// The GLSL SkyUBO block in std140 (288 B), padded by hand. sky_render.frag and sky_stars_billboard.vert
// declare all of it; sky_stars_billboard.frag and sky_view_lut.comp declare a prefix.
struct SkyUBOGPU
{
    Mathematics::Vector3 cameraPosition; float exposureEV;
    Mathematics::Vector3 cameraRight;    float pad0;
    Mathematics::Vector3 cameraUp;       float pad1;
    Mathematics::Vector3 cameraForward;  float skyPan2D;
    Mathematics::Vector3 sunDirection;   float sunAngularRadius;
    Mathematics::Vector3 moonDirection;  float moonIntensity;
    float moonAngularRadius;
    float skyRotateAroundZenithRadians;
    // The view's static exposure (PostProcessSettings::Exposure): the exposure the tonemap applies
    // while Auto exposure does not resolve.
    float staticExposure;
    float moonUboPad2;
    Mathematics::Vector3 sunColor;       float sunIntensity;
    // autoExposureResolves = 1: the view's Auto exposure resolves, so its exposure history is current.
    float timeOfDayHours;    float autoExposureResolves;
    float viewportAspect;    float tanHalfFovY;
    Mathematics::Vector2 viewportResolution; float nightSkyBlend; float skyTimeSeconds;
    // x = limiting magnitude (V), y = star highlight compression (1 = physical),
    // z = twinkle amount at airmass 10, w = twinkle rate.
    Mathematics::Vector4 starModel;
    // x = HDRI rotation in radians; y = HDRI intensity, or kSkyHdriProceduralSentinel (< 0) for
    // the procedural sky; z = the stars' artistic glow (0 = none); w = 1 when faint stars fade to white.
    Mathematics::Vector4 skyboxParams;
    // x = the falling stars' slot count, the first instances of the star billboard's draw (0 = off);
    // y = the mean interval between two falling stars in seconds; zw unused.
    Mathematics::Vector4 fallingStarParams;
    // Gradient sky: .rgb = scene-linear premultiplied color, gradientSkyTop.w = mode sentinel
    // (>= 0.5 -> render the gradient instead of the atmosphere). Blended by view-dir.y.
    Mathematics::Vector4 gradientSkyTop;
    Mathematics::Vector4 gradientSkyHorizon;
    Mathematics::Vector4 gradientSkyBottom;
    // x = star core size (1 = physical), y = the spikes' share of the glow, z = spike length in glow
    // radii, w = the star shape (0 = point, 1 = sparkle). Only the star billboard reads it.
    Mathematics::Vector4 starShape;
    // The unit direction from the planet's center to cameraPosition (SkyPlanetEye::Up): the up of the sky and the
    // stars. The render pass fills it; the sky-view LUT pass leaves it zero and its shader does not declare it.
    Mathematics::Vector3 eyeRadial; float eyeRadialPad;
};

static_assert(sizeof(SkyUBOGPU) == 288, "SkyUBOGPU must match GLSL SkyUBO std140 layout");
static_assert(offsetof(SkyUBOGPU, sunColor) == 112, "SkyUBO sunColor offset mismatch");
static_assert(offsetof(SkyUBOGPU, starModel) == 160, "SkyUBO starModel offset mismatch");
static_assert(offsetof(SkyUBOGPU, skyboxParams) == 176, "SkyUBO skyboxParams offset mismatch");
static_assert(offsetof(SkyUBOGPU, fallingStarParams) == 192, "SkyUBO fallingStarParams offset mismatch");
static_assert(offsetof(SkyUBOGPU, gradientSkyTop) == 208, "SkyUBO gradientSkyTop offset mismatch");
static_assert(offsetof(SkyUBOGPU, gradientSkyHorizon) == 224, "SkyUBO gradientSkyHorizon offset mismatch");
static_assert(offsetof(SkyUBOGPU, gradientSkyBottom) == 240, "SkyUBO gradientSkyBottom offset mismatch");
static_assert(offsetof(SkyUBOGPU, starShape) == 256, "SkyUBO starShape offset mismatch");
static_assert(offsetof(SkyUBOGPU, eyeRadial) == 272, "SkyUBO eyeRadial offset mismatch");

// std140 parameters for sky_horizon_mean.comp (16 bytes).
struct SkyHorizonMeanParamsGPU
{
    float azimuthOffsetRadians = 0.0f;
    uint32_t averageAlongRow = 0u;
    float pad0 = 0.0f;
    float pad1 = 0.0f;
};
static_assert(sizeof(SkyHorizonMeanParamsGPU) == 16, "SkyHorizonMeanParamsGPU must be 16 bytes");

// Engine-owned moon art, relative to the install assets root. The Editor's and Player's
// asset staging copy the repo's Engine/Assets/Textures tree next to the executable, so this is a
// staged-tree path and never a repo path.
inline constexpr const char* kSkyMoonFullTextureRelativePath = "Textures/Sky/MoonPhases/moon_full.png";

// The sky picture at `path` (the moon's art) decoded to 8-bit RGBA, from the game's mounted content, else from the
// disk; not Valid when it does not read or decode. Needs no device: the sky uploads the result.
Image::Image8 DecodeSkyPicture(const std::filesystem::path& path);

class SkyRenderer
{
  public:
    struct Config
    {
        uint32_t skyViewLutWidth = 256;
        uint32_t skyViewLutHeight = 256;

        uint32_t transmittanceLutWidth = 256;
        uint32_t transmittanceLutHeight = 64;

        // Hillaire multiscatter LUT is a coarse 2D table (sunCosZenith x height);
        // 32x32 is the production size — the data is very low-frequency.
        uint32_t multiscatterLutSize = 32;

        // Where the host staged the engine assets (ApplicationPaths::GetInstallAssetsRoot()).
        // The renderer does not derive it: install layout is the host's concern, and this
        // module has no dependency that can answer it. Empty leaves engine-owned sky art
        // unresolvable, which the load path reports rather than silently substituting.
        std::filesystem::path installAssetsRoot;
    };

    // Set0 binding indices for each sky pipeline, resolved from the shaderpkg's
    // reflected meta by name at CreatePipelines. Both this class's pipeline
    // layouts and SkyRenderNode's transient descriptor sets are built from these
    // (single source of truth), so a shader layout edit stays in lockstep with
    // the C++ binds. Defaults are the GLSL literals used as a reflection-miss
    // fallback. Only the INDEX comes from reflection; descriptor types stay
    // explicit (the reflected type enum is unreliable for images).
    struct SkyBindingSlots
    {
        struct
        {
            uint32_t TransLUT = 0; // uTransLUT (storage image)
            uint32_t Atmos = 1;    // uAtmos (UBO)
        } Transmittance;
        struct
        {
            uint32_t MultiscatterLUT = 0;  // oMultiscatterLUT (storage image)
            uint32_t TransmittanceLUT = 1; // uTransmittanceLUT (sampler)
            uint32_t Atmos = 2;            // uAtmos (UBO)
        } Multiscatter;
        struct
        {
            uint32_t SkyViewLUT = 0;       // oSkyViewLUT (storage image)
            uint32_t TransmittanceLUT = 1; // uTransmittanceLUT (sampler)
            uint32_t Atmos = 2;            // uAtmos (UBO)
            uint32_t Sky = 3;              // uSky (UBO)
            uint32_t MultiscatterLUT = 4;  // uMultiscatterLUT (sampler)
        } SkyViewLut;
        struct
        {
            uint32_t Table = 0;            // oTable (SSBO)
            uint32_t TransmittanceLUT = 1; // uTransmittanceLUT (sampler)
            uint32_t Atmos = 2;            // uAtmos (UBO)
            uint32_t MultiscatterLUT = 4;  // uMultiscatterLUT (sampler)
        } IrradianceTable;
        struct
        {
            uint32_t Mean = 0;        // oMean (SSBO, vec4)
            uint32_t SkyBackdrop = 1; // uSkyBackdrop (sampler)
            uint32_t Params = 2;      // uParams (UBO, SkyHorizonMeanParamsGPU)
        } HorizonMean;
        struct
        {
            uint32_t Sky = 0;        // uSky (UBO)
            uint32_t SkyViewLUT = 1; // uSkyViewLUT (sampler)
            uint32_t Atmos = 2;      // uAtmos (UBO)
            uint32_t TransLUT = 3;   // uTransLUT (sampler)
            uint32_t MoonFull = 4;   // uMoonFullTexture (sampler)
            uint32_t Exposure = 5;   // uExposure (SSBO, the view's ExposureHistory)
            // The height fog variant (sky_render_fog) only:
            uint32_t ViewParams = 6;        // ViewParams (UBO): the pixel's direction and the far plane
            uint32_t HeightFog = 7;         // HeightFogParams (UBO)
            uint32_t HeightFogBackdrop = 8; // uHeightFogBackdrop (sampler): the backdrop the fog's sky colour reads
        } SkyRender;
        struct
        {
            uint32_t Stars = 0;      // sb (SSBO)
            uint32_t Sky = 1;        // uSky (UBO)
            uint32_t Exposure = 2;   // uExposure (SSBO, the view's ExposureHistory)
            uint32_t SkyViewLUT = 3; // uSkyViewLUT (sampler): the sky behind each star, for its contrast
            uint32_t Atmos = 4;      // uAtmos (UBO)
            uint32_t TransLUT = 5;   // uTransLUT (sampler): each star's extinction
            uint32_t Compensation = 6; // uCompensation (SSBO, the view's exposure compensation state)
            uint32_t HeightFog = 7;  // HeightFogParams (UBO), the height fog variant (sky_stars_billboard_fog) only
        } StarBillboard;
    };

    SkyRenderer();
    ~SkyRenderer();

    bool Initialize(IDevice* device, const Config& config);

    // Q6 slice 4 (§8-completion): after an in-place device rebuild, the LUT
    // textures, samplers, star SSBO and per-frame UBOs are dead but their handles
    // still read IsValid(). Re-run Initialize (which overwrites every handle with a
    // fresh resource — no DestroyTexture/Buffer on the dead ones, so no double-free)
    // and reset the one-shot LUT-compute flags so the transmittance / sky-view /
    // multiscatter LUTs recompute into the fresh textures. The lazily-loaded moon
    // texture is zeroed so its getter reloads it.
    void ReprovisionAfterDeviceRebuild();

    struct CameraState
    {
        Mathematics::Vector3 position = {0.0f, 0.0f, 0.0f};
        // LH +Z. Live sky does not read this (SkyRenderNode::ExtractCameraVectors
        // copies view row 2). The default must still match that convention so a
        // future SetCamera caller does not inherit a right-handed look.
        Mathematics::Vector3 forward = {0.0f, 0.0f, 1.0f};
        Mathematics::Vector3 up = {0.0f, 1.0f, 0.0f};
        Mathematics::Vector3 right = {1.0f, 0.0f, 0.0f};
        float fovYDegrees = 60.0f;
        float aspect = 1.777f;
        uint32_t viewportWidth = 1280;
        uint32_t viewportHeight = 720;
    };

    void SetCamera(const CameraState& camera);

    void Update(const SkySettings& settings, const SkySystemState& state);

    /// Earth's atmosphere on `planet` with `aerosol`: its radius, center and atmosphere height,
    /// with the air's scale heights and densities scaled to that height (SkyPlanet::AtmosphereHeight).
    static void FillAtmosphere(AtmosphereParametersGPU& atmo, const SkyPlanet& planet, const SkyAerosol& aerosol);

    /// The sky-view LUT's texel format for a device that loads kernels of the given kind.
    ///
    /// The LUT stores absolute scene-linear radiance (1.0 = 203 nits, never pre-exposed), from a
    /// noon sky near 30 down to a moonless night near 8e-7. Binary16's smallest normal is 6.1e-5,
    /// and its subnormals are 6e-8 apart, so the SPIR-V kernel writes RGBA32F. The compat (WGSL)
    /// kernel keeps RGBA16F: WebGPU filters 32-bit floats only behind an optional feature. The
    /// kernel's storage qualifier (sky_view_lut.comp) and this format change together.
    static TextureFormat SkyViewLutFormat(ShaderSourceKind kernels);

    IDevice* GetDevice() const { return m_Device; }
    const Config& GetConfig() const { return m_Config; }
    TextureHandle GetTransmittanceLutTexture() const { return m_TransmittanceLutTex; }
    TextureHandle GetSkyViewLutTexture() const { return m_SkyViewLutTex; }
    TextureHandle GetMultiscatterLutTexture() const { return m_MultiscatterLutTex; }
    TextureHandle EnsureMoonFullTexture();
    SamplerHandle GetLinearSampler() const { return m_LinearSampler; }
    // Sampler for the sky-view LUT reads only: Repeat on u so the full-circle
    // azimuth wraps seamlessly across u=0/1, ClampToEdge on v for the elevation
    // poles. Other LUT reads (transmittance, multiscatter, moon) keep using the
    // fully-clamped m_LinearSampler.
    SamplerHandle GetSkyViewSampler() const { return m_SkyViewSampler; }
    // Lazy-intern the compute / graphics pipeline ids on first call. Subsequent
    // calls return the cached id. Thread-safe: intern is idempotent across
    // callers via the device's pipeline cache.
    ComputePipelineId  EnsureTransmittanceId(IDevice& device);
    ComputePipelineId  EnsureMultiscatterId(IDevice& device);
    ComputePipelineId  EnsureSkyViewLutId(IDevice& device);
    ComputePipelineId  EnsureSkyHorizonMeanId(IDevice& device);
    ComputePipelineId  EnsureSkyIrradianceTableId(IDevice& device);
    /// Imports the horizon ring mean (one vec4) from the frame's persistent pool, so each window's pool holds
    /// its own mean. The frame's first import of a fresh buffer declares a zero fill ahead of every reader.
    /// The frame's PersistentBufferContentKey of the import is SkyHorizonMeanContentKey of the sky digest that the
    /// mean pass committed after its last recorded dispatch, 0 for none.
    static RenderGraph::RGBuffer ImportSkyHorizonMean(RenderGraph::RGFrame& frame);
    /// The content key that the mean pass compares and commits for a sky digest. 0 is a buffer that no pass wrote,
    /// so a digest of 0 takes the key 1.
    static constexpr uint64_t SkyHorizonMeanContentKey(uint64_t digest) { return digest != 0 ? digest : 1; }
    void CountSkyHorizonMeanDispatch() { ++m_SkyHorizonMeanDispatchCount; }
    // The sky, with the height fog's sky fill over it when heightFog is set (sky_render_fog). The
    // height fog variants exist only where their packages were built (HasHeightFogPipelines).
    GraphicsPipelineId EnsureSkyRenderId(IDevice& device, bool heightFog);
    // The stars, added to colour 0 (scene colour) and colour 1 (the star light, R16F luminance),
    // dimmed by the height fog's sky fill when heightFog is set (sky_stars_billboard_fog).
    GraphicsPipelineId EnsureStarBillboardId(IDevice& device, bool heightFog);
    // Whether the height fog variants of the sky and the stars loaded. A runtime without their
    // packages (the web player, whose graph declares no height fog) draws the sky without the fill.
    bool HasHeightFogPipelines() const { return m_HasHeightFogPipelines; }
    BufferHandle GetStarSSBO() const { return m_StarSSBO; }
    /// The instance count that draws every star of the field down to the limiting magnitude, plus
    /// the quarter magnitude over which the vertex shader fades the limit out.
    uint32_t GetStarInstanceCount(float limitingMagnitude) const;
    bool IsTransmittanceComputed() const { return m_TransmittanceComputed; }
    /// The transmittance LUT is parameterized on the planet's radius, atmosphere height, and aerosol:
    /// it is current only for the planet and aerosol it was baked for.
    bool IsTransmittanceCurrentFor(const SkyPlanet& planet, const SkyAerosol& aerosol) const
    {
        return m_TransmittanceComputed && m_TransmittancePlanetRadius == planet.Radius &&
               m_TransmittanceAtmosphereHeight == planet.AtmosphereHeight &&
               m_TransmittanceAerosol == aerosol;
    }
    void MarkTransmittanceComputed(const SkyPlanet& planet, const SkyAerosol& aerosol)
    {
        m_TransmittanceComputed = true;
        m_TransmittancePlanetRadius = planet.Radius;
        m_TransmittanceAtmosphereHeight = planet.AtmosphereHeight;
        m_TransmittanceAerosol = aerosol;
    }

    /// The digest state of one sky-view LUT: SkyRenderNode skips the dispatch while it is current and
    /// marks it after the dispatch runs. Capture readers fold HeldDigest() into their digests, so
    /// they bake again once the LUT catches up with a change.
    SkyViewLutDigestState& SkyViewLutState(SkyViewLut lut)
    {
        return lut == SkyViewLut::Surface ? m_SurfaceSkyViewLutState : m_CameraSkyViewLutState;
    }
    const SkyViewLutDigestState& SkyViewLutState(SkyViewLut lut) const
    {
        return lut == SkyViewLut::Surface ? m_SurfaceSkyViewLutState : m_CameraSkyViewLutState;
    }

    /// Creates the surface sky-view LUT (the sky over the ground under the camera) on first use. The
    /// renderer owns it beside its digest state, so every window reads the one texture the state
    /// describes. False when the device cannot create it.
    bool EnsureSurfaceSkyViewLut();
    /// Imports one sky-view LUT for a reader or a bake. A LUT that no pass has computed holds no texels, so the
    /// graph takes its content as undefined. Call EnsureSurfaceSkyViewLut before an import of the surface LUT.
    RenderGraph::RGTexture ImportSkyViewLut(RenderGraph::RGFrame& frame, SkyViewLut lut) const;
    /// Import the transmittance LUT and the multiscatter LUT by the same rule: a stale LUT keeps its texels until its
    /// bake writes it, and a LUT that no pass has computed is taken as undefined.
    RenderGraph::RGTexture ImportTransmittanceLut(RenderGraph::RGFrame& frame) const;
    RenderGraph::RGTexture ImportMultiscatterLut(RenderGraph::RGFrame& frame) const;
    /// Set by SkyRenderNode on every frame it declares: true while the camera's eye is not at the bake
    /// height of the ground under it, where the image-based lighting needs the sky over the ground.
    void SetLightingNeedsSurfaceSkyViewLut(bool needed) { m_LightingNeedsSurfaceSkyViewLut = needed; }
    /// The sky-view LUT the image-based lighting bakes from: the surface LUT while the lighting needs
    /// it and it holds a computed sky, else the camera's LUT.
    SkyViewLut LightingSkyViewLut() const
    {
        if (m_LightingNeedsSurfaceSkyViewLut && m_SurfaceSkyViewLutState.IsComputed())
            return SkyViewLut::Surface;
        return SkyViewLut::Camera;
    }
    /// The local up of the eye the lighting's sky-view LUT holds the sky of once this frame's
    /// dispatches run: the +Y of cubes baked from it.
    const Mathematics::Vector3& LightingBakeEyeUp() const { return SkyViewLutState(LightingSkyViewLut()).HeldEyeUp(); }
    /// Meters: the height of that eye over the planet's surface.
    float LightingBakeEyeAltitude() const { return SkyViewLutState(LightingSkyViewLut()).HeldEyeAltitude(); }
    /// Meters (Earth's atmosphere): the lighting's bake height for `settings`' ground, walked at
    /// kSkyLightingBakeMetersPerSecond on the clock once the cubes hold it (`cubesBakeAltitudeMeters`); at once with
    /// no cubes or after IsSkyLightCut (the main camera, a new planet or ground world). One memory for every window.
    float TrackSurfaceBakeAltitude(const SkySettings& settings, const Mathematics::Vector3& camera, double timeSeconds,
                                   std::optional<float> cubesBakeAltitudeMeters);

    // The multiscatter LUT and the irradiance table use the same scattering parameters.
    bool IsMultiscatterCurrentFor(uint64_t inputDigest) const
    {
        return m_MultiscatterComputedOnce && m_MultiscatterInputDigest == inputDigest;
    }
    void MarkMultiscatterComputed(uint64_t inputDigest)
    {
        m_MultiscatterInputDigest = inputDigest;
        m_MultiscatterComputedOnce = true;
    }

    /// The sky irradiance table (SkyIrradianceTable.h) is a function of the atmosphere only. The node
    /// dispatches it when `atmosphereDigest` differs from the digest of the last dispatch.
    bool IsSkyIrradianceTableCurrentFor(uint64_t atmosphereDigest) const
    {
        return m_SkyIrradianceTableDispatched && m_SkyIrradianceTableDigest == atmosphereDigest;
    }
    /// Begins one table readback into the next ring slot at declaration, tagged with the digest the
    /// dispatch is for. Invalid when the ring cannot be created or has no free slot.
    BufferHandle BeginSkyIrradianceTableWrite(const RenderGraph::RGFrame& frame, uint64_t atmosphereDigest);
    /// Records the slot's resolve after the dispatch and marks the table dispatched for the digest.
    void FinishSkyIrradianceTableWrite(CommandList* commandList, BufferHandle slot, uint64_t atmosphereDigest);
    /// Takes the newest landed table reading, if any. Called once per frame on the render thread.
    void PollSkyIrradianceTable();
    /// The landed table for the atmosphere of the last dispatch, or null while none has landed: a
    /// reading of an older atmosphere is never returned, and a slot is read only after its frame completed.
    const SkyIrradianceTable* LandedSkyIrradianceTable() const
    {
        return m_HasSkyIrradianceTable && m_SkyIrradianceTableReadingDigest == m_SkyIrradianceTableDigest
                   ? &m_SkyIrradianceTable
                   : nullptr;
    }
    void OnFrameSubmitted(const RenderGraph::RGFrame& frame, const IDevice::GpuSyncToken& token);
    void OnFrameStreamRetired(const RenderGraph::RGFrame& frame);

    const SkySettings& GetSettings() const { return m_Settings; }
    const SkySystemState& GetSystemState() const { return m_State; }
    const CameraState& GetCamera() const { return m_Camera; }

    // Reflected set0 binding indices shared with SkyRenderNode (see SkyBindingSlots).
    const SkyBindingSlots& GetBindingSlots() const { return m_Bindings; }
    // The descriptor sets SkyRenderNode binds against the sky and star pipelines, built by
    // Initialize. Their layouts are the pipelines' own set0 layouts: WebGPU refuses a bind group
    // whose layout differs from its pipeline's in any entry.
    const DescriptorSetDesc& GetSkyRenderSetDesc(bool heightFog) const
    {
        return heightFog ? m_SkyRenderFog.SetDesc : m_SkyRender.SetDesc;
    }
    const DescriptorSetDesc& GetStarBillboardSetDesc(bool heightFog) const
    {
        return heightFog ? m_StarBillboardFog.SetDesc : m_StarBillboard.SetDesc;
    }

    uint32_t GetFrameSlot(IDevice* device) const;

    BufferHandle GetSkyViewLutSkyUBO(uint32_t slot) const { return m_SkyViewLutSkyUBO[slot]; }
    BufferHandle GetSkyViewLutAtmoUBO(uint32_t slot) const { return m_SkyViewLutAtmoUBO[slot]; }
    BufferHandle GetMultiscatterAtmoUBO(uint32_t slot) const { return m_MultiscatterAtmoUBO[slot]; }
    BufferHandle GetSkyRenderUBO(uint32_t slot) const { return m_SkyRenderUBO[slot]; }
    BufferHandle GetTransmittanceAtmoUBO(uint32_t slot) const { return m_TransmittanceAtmoUBO[slot]; }
    BufferHandle GetRenderAtmoUBO(uint32_t slot) const { return m_RenderAtmoUBO[slot]; }

  private:
    friend struct SkyRendererTestAccess;

    // A sky-view LUT texture at the configured size, in the format the device's kernels write.
    TextureHandle CreateSkyViewLut(const char* debugName) const;

    // A sky draw pipeline: its description, the descriptor set its node binds against it, and the
    // interned id (on first Ensure).
    struct SkyDrawPipeline
    {
        PipelineDesc Pipe;
        DescriptorSetDesc SetDesc;
        GraphicsPipelineId Id{};
    };

    bool CreateSkyRenderPipeline(const char* packagePath, bool heightFog, SkyDrawPipeline& out);
    bool CreateStarBillboardPipeline(const char* packagePath, bool heightFog, SkyDrawPipeline& out);
    GraphicsPipelineId EnsureDrawPipelineId(IDevice& device, SkyDrawPipeline& pipeline);

    IDevice* m_Device = nullptr;
    Config m_Config;
    SkyBindingSlots m_Bindings;

    TextureHandle m_TransmittanceLutTex;
    TextureHandle m_SkyViewLutTex;
    TextureHandle m_SurfaceSkyViewLutTex;
    TextureHandle m_MultiscatterLutTex;
    TextureHandle m_MoonFullTexture;
    SamplerHandle m_LinearSampler;
    SamplerHandle m_SkyViewSampler;

    // Source PipelineDescs kept as shader/state holders during pipeline
    // construction; descs are translated into interned compute/graphics ids
    // on first Execute and the resulting ids drive lookup thereafter.
    PipelineDesc m_TransmittancePipe;
    PipelineDesc m_MultiscatterPipe;
    PipelineDesc m_SkyViewLutPipe;
    PipelineDesc m_SkyHorizonMeanPipe;
    PipelineDesc m_SkyIrradianceTablePipe;
    SkyDrawPipeline m_SkyRender;
    SkyDrawPipeline m_SkyRenderFog;
    SkyDrawPipeline m_StarBillboard;
    SkyDrawPipeline m_StarBillboardFog;
    bool m_HasHeightFogPipelines = false;

    ComputePipelineId  m_TransmittanceId{};
    ComputePipelineId  m_MultiscatterId{};
    ComputePipelineId  m_SkyViewLutId{};
    ComputePipelineId  m_SkyHorizonMeanId{};
    ComputePipelineId  m_SkyIrradianceTableId{};
    uint32_t m_SkyHorizonMeanDispatchCount = 0;
    BufferHandle m_StarSSBO;
    uint32_t m_StarCount = 0;
    // The drawn field's magnitudes, brightest first: GetStarInstanceCount's prefix search.
    std::vector<float> m_StarMagnitudes;

    static constexpr uint32_t kMaxFramesInFlight = IDevice::kMaxSupportedFramesInFlight;
    uint32_t m_FramesInFlight = 1;

    BufferHandle m_SkyViewLutSkyUBO[kMaxFramesInFlight] = {};
    BufferHandle m_SkyViewLutAtmoUBO[kMaxFramesInFlight] = {};
    BufferHandle m_MultiscatterAtmoUBO[kMaxFramesInFlight] = {};
    BufferHandle m_SkyRenderUBO[kMaxFramesInFlight] = {};
    BufferHandle m_TransmittanceAtmoUBO[kMaxFramesInFlight] = {};
    BufferHandle m_RenderAtmoUBO[kMaxFramesInFlight] = {};

    bool m_TransmittanceComputed = false;
    float m_TransmittancePlanetRadius = 0.0f;
    float m_TransmittanceAtmosphereHeight = 0.0f;
    SkyAerosol m_TransmittanceAerosol{};
    SkyViewLutDigestState m_CameraSkyViewLutState;
    SkyViewLutDigestState m_SurfaceSkyViewLutState;
    float m_SurfaceBakeAltitude = 0.0f;
    // The height the walk moves toward: SkyLightingBakeAltitude held against its own last value.
    float m_SurfaceBakeTarget = 0.0f;
    // The main camera, the clock, the planet and the ground's world at the last call, for the cut; false before the
    // first call.
    bool m_SurfaceBakeTracked = false;
    Mathematics::Vector3 m_SurfaceBakeCamera{};
    double m_SurfaceBakeTimeSeconds = 0.0;
    SkyPlanet m_SurfaceBakePlanet{};
    uint64_t m_SurfaceBakeWorldId = 0;
    // Seconds on the clock: the time of the last move of the bake height, or of the last call while it rested.
    double m_SurfaceBakeStepTimeSeconds = 0.0;
    // Calls since the bake height last moved while the cubes did not hold it.
    uint32_t m_SurfaceBakeHeldCalls = 0;
    bool m_LightingNeedsSurfaceSkyViewLut = false;
    uint64_t m_MultiscatterInputDigest = 0;
    bool m_MultiscatterComputedOnce = false;

    // The table's readback: the dispatch writes a ring slot, read once its frame completed. Each write
    // has a sequence number; a slot is read only when its write's dispatch was recorded.
    struct SkyIrradianceTableSlotTag
    {
        uint64_t AtmosphereDigest = 0;
        uint64_t Sequence = 0;
    };
    RenderGraph::RGReadbackRing<SkyIrradianceTableSlotTag> m_SkyIrradianceTableRing;
    uint64_t m_SkyIrradianceTableBegunSequence = 0;
    BufferHandle m_SkyIrradianceTableBegunSlot{};
    uint64_t m_SkyIrradianceTableFinishedSequence = 0;
    uint64_t m_SkyIrradianceTableDigest = 0;
    bool m_SkyIrradianceTableDispatched = false;
    uint32_t m_SkyIrradianceTableDispatchCount = 0;
    SkyIrradianceTable m_SkyIrradianceTable{};
    uint64_t m_SkyIrradianceTableReadingDigest = 0;
    bool m_HasSkyIrradianceTable = false;

    bool CreatePipelines();
    void GenerateStarCatalog();
    void DestroyResources();

    SkySettings m_Settings;
    SkySystemState m_State;
    CameraState m_Camera;
};

} // namespace Rendering
} // namespace GameEngine
