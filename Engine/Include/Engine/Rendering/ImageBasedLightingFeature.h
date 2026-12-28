#pragma once

#include "Engine/Rendering/AmbientFloorData.h" // AmbientFloorData (authored ambient floor, uploaded via EnvData)
#include "Engine/Rendering/IRenderFeature.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"         // ViewId
#include "Rendering/Core/DeviceFrameCounter.h" // unwraps the device frame index for the EnvData ring
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "Rendering/Utils/IBLSet.h" // IBLSet + Device.h (TextureHandle, SamplerHandle, BufferHandle)
#include "Types/FlatMap.h"
#include "Types/ScopedSubscription.h"

#include <cstdint>
#include <memory>
#include <optional>

namespace GameEngine
{
namespace Rendering
{
class IDevice;
enum class MaterialKeyword : uint64_t;
} // namespace Rendering

namespace Engine::Renderer
{

class IEnvironmentSource;
class ViewRegistry;
struct EnvironmentSkyLightScale;
struct EnvironmentSourceIdentity;

/// Which sky light the views of a spherical planet draw with: each view's own share by its height
/// (Rendering::SkyLightViewPlanetShare), or one light for every view. A debug control for captures; never saved.
enum class SkyLightVariantOverride : uint8_t
{
    Automatic,
    Planet,
    Plain,
};

/// One view's sky light on a spherical planet, as the feature holds it between frames.
struct SkyLightViewState
{
    /// The height over the planet's radius of the ground under the view's camera, in meters
    /// (SkyEnvironmentSystem writes it each frame); nullopt until it is written.
    std::optional<float> GroundAltitudeMeters;
    /// The view camera's height over that ground at the last decision, in meters.
    float HeightOverGroundMeters = 0.0f;
    /// The height rule's share of the planet light at the last decision, 0 to 1 (SkyLightViewPlanetShare); nullopt
    /// before the view's first decision.
    std::optional<float> RuleShare;
    /// The share the view drew at the last decision: the rule's, reached at a limited rate (StepSkyLightViewShare).
    float DrawnShare = 0.0f;
    /// The camera's eye and the real clock's time at the last decision, for the rate and the cut test.
    Mathematics::WorldPosition Eye{};
    double TimeSeconds = 0.0;
    /// The view's world and the planet's center and radius (meters) at the last decision: another is a cut.
    uint64_t WorldId = 0;
    Mathematics::Vector3 PlanetCenter{};
    float PlanetRadius = 0.0f;
    /// The frame of the last decision.
    uint64_t Frame = 0;
};

// Owns the GPU resources for image-based lighting: a diffuse irradiance cube, a
// prefiltered specular cube, a shared split-sum BRDF LUT, their samplers, and the
// EnvData UBO. Engine-shared and view-independent — the environment is a function
// of the sun/atmosphere, not the camera — so one set is bound into every view's
// world pass (unlike the per-view ShadowMapRenderFeature).
//
// Initialize seeds the cubes as a 1x1x6 ambient-constant fallback so the IBL
// binding is always valid (the old flat-ambient look, never black) before any
// source bakes real cubes. An IEnvironmentSource (Stage 2: the sky) then fills
// them through the IBL generation node. The BRDF LUT is environment-independent
// and baked once, shared across all sources.
class ImageBasedLightingFeature final : public IRenderFeature
{
  public:
    // Constructor + destructor are out-of-line so the owned unique_ptr<IEnvironmentSource>
    // member only needs the complete type in the .cpp (not at EnsureFeature sites).
    ImageBasedLightingFeature();
    ~ImageBasedLightingFeature() override;

    // Set-0 layout shared by every environment convolve compute pass (sky and
    // scene-probe sources run the same shaders): a sampled cube (b0) and a
    // writable rgba16f array image (b1). One definition, because the WebGPU
    // annotations (view dimension, storage format) live in the layout and a
    // drifted copy fails only at bind-group creation, only on that backend.
    static const Rendering::DescriptorSetLayoutDesc& ConvolveSet0();

    bool Initialize(GameEngine::Rendering::IDevice* device);
    bool IsInitialized() const { return m_Initialized; }

    // Q6 slice 4 (§8-completion): re-seed the ambient-fallback cubes + BRDF LUT +
    // samplers + EnvData UBOs after a device rebuild (so the world-pass IBL binding
    // is valid on the first resumed frame — never black), and re-arm the bake so the
    // real sky/probe cubes re-convolve over the next frames (IBL visibly pops in).
    void OnDeviceRebuilt(GameEngine::Rendering::IDevice* device) override;

    // Forwards to the active environment source: a scene-capturing source
    // submits its capture-view culling here.
    void OnScheduleCulling(const FeatureCullingContext& ctx) override;
    /// Publishes the active source's finished bake (IEnvironmentSource::PublishFinishedBake). Call before the
    /// frame's draws are emitted: they bind the cubes by handle.
    void PublishFinishedBake();

    // Resources bound into the world pass by RenderServices::ResolvePassResources
    // (gated on MaterialKeyword::IBL), keyed by the GLSL names ge_irradianceCube /
    // ge_prefilterCube / ge_brdfLUT / "Env".
    GameEngine::Rendering::TextureHandle GetIrradianceCube() const { return m_Set.diffuseEnvTex; }
    GameEngine::Rendering::TextureHandle GetPrefilterCube() const { return m_Set.specularEnvTex; }
    GameEngine::Rendering::TextureHandle GetBrdfLut() const { return m_Set.brdfLutTex; }
    GameEngine::Rendering::SamplerHandle GetCubeSampler() const { return m_CubeSampler; }
    GameEngine::Rendering::SamplerHandle GetLutSampler() const { return m_LutSampler; }

    // Square edge length defaults and limits for the env-capture / prefilter GPU
    // targets. Reflection probes may request another resolution; the feature
    // resizes the shared bake resources before the probe bake imports them.
    static constexpr uint32_t kDefaultEnvCaptureSize = 256;
    static constexpr uint32_t kMinEnvCaptureSize = 32;
    static constexpr uint32_t kMaxEnvCaptureSize = 1024;
    static constexpr uint32_t kIrradianceSize = 64;
    static constexpr uint32_t kBrdfLutSize = 512;

    // Byte size of the EnvData UBO (std140; mirrored by EnvDataGpu in the .cpp and
    // static_asserted against this). The zero-filled pre-init fallback buffer in
    // RenderServices must be exactly this size — a shorter buffer leaves shader
    // reads of the tail fields (the ambient-floor block) out of bounds.
    static constexpr uint32_t kEnvDataBytes = 4544;

    // Full mip chain for the env capture cube. The
    // capture pass renders mip 0; a box-downsample compute fills mips 1..N-1 BEFORE
    // the convolve/prefilter read it. Mip-based filtering (textureLod into this
    // chain) pre-blurs the thin high-frequency horizon glow so the GGX prefilter
    // and cosine convolve never firefly/band, even at low sample counts.
    static constexpr uint32_t kMaxEnvCaptureMipCount = 11;

    // Specular prefilter mip chain length at max resolution. Runtime mip count
    // keeps the final prefilter mip around 16x16, matching the original 256 -> 5
    // mip setup while allowing sharper high-resolution probe captures.
    static constexpr uint32_t kMaxPrefilterMipCount = 7;

    // Highest valid specular prefilter mip INDEX (= mipCount - 1). Single source
    // for the shader's roughness->lod mapping; uploaded as EnvData.prefilterMaxMip.
    uint32_t GetEnvCaptureSize() const { return m_EnvCaptureSize; }
    uint32_t GetPrefilterSize() const { return m_PrefilterSize; }
    uint32_t GetPrefilterMaxMip() const { return m_PrefilterMipCount > 0 ? m_PrefilterMipCount - 1 : 0; }
    uint32_t GetPrefilterMipCount() const { return m_PrefilterMipCount; }
    static uint32_t NormalizeCaptureResolution(uint32_t requested);
    bool EnsureCaptureResolution(uint32_t requested);

    void SetIblIntensity(float v) { m_IblIntensity = v; }
    float GetIblIntensity() const { return m_IblIntensity; }

    // Authored additive ambient irradiance floor (AmbientLight component), pushed each frame by
    // AmbientLightSystem and written into the EnvData UBO by UploadEnvData — the additive analogue
    // of the source's multiplicative AmbientGradientTint, and independent of whether a sky source is
    // active. The default (Mode 0) is a zero floor, so a scene with no AmbientLight is byte-identical
    // to a build without the feature.
    void SetAmbientFloor(const AmbientFloorData& floor) { m_AmbientFloor = floor; }
    const AmbientFloorData& GetAmbientFloor() const { return m_AmbientFloor; }

    // Refresh this device frame's EnvData UBO element from the current scalars
    // (iblIntensity, the prefilter mip cap, the ambient floor, the source's tint and
    // local box projection) and return the buffer to bind. Those scalars are dynamic —
    // the SkyEnvironment slider and the AmbientLight component drive them — so the UBO
    // is an IDevice::GetFrameRingDepth()-deep ring and the GPU never reads the element the CPU is
    // overwriting; the ordering that rests on is stated at the selection site.
    //
    // The element is not nameable from outside: every consumer binds the handle this
    // returns, so a frame's writer and all its readers agree by construction. Idempotent
    // within a device frame — the IBL gen node, each view's world pass, the ocean and the
    // grass contributor all refresh and bind the same element. Invalid before Initialize.
    GameEngine::Rendering::BufferHandle UploadEnvData(GameEngine::Rendering::IDevice* device);

    // The active environment source (Stage 2: SkyEnvironmentSource). Owned here
    // (engine-shared lifetime) so the bake passes' activation predicates, which
    // capture the source and can outlive the node that created it, never dangle.
    // Null keeps the ambient-fallback cubes (no reflections, no regression).
    void SetEnvironmentSource(std::unique_ptr<IEnvironmentSource> src) { m_Source = std::move(src); }
    void ClearEnvironmentSource() { m_Source.reset(); }
    IEnvironmentSource* GetEnvironmentSource() const { return m_Source.get(); }
    /// The identity of the environment source that the IBL uses. Kind None when no source is set
    /// or the source has no content: the IBL then adds no light.
    EnvironmentSourceIdentity GetEnvironmentSourceIdentity() const;

    GameEngine::Rendering::IBLSet& GetSet() { return m_Set; }

    // Stage 2 bake resources, written by SkyEnvironmentSource via the IBL gen node:
    // the sky capture cube (sampled by the convolves) + the storage views the
    // convolve / per-mip prefilter compute writes into.
    GameEngine::Rendering::TextureHandle GetEnvCaptureTex() const { return m_EnvCaptureTex; }
    GameEngine::Rendering::TextureViewHandle GetEnvCaptureCubeView() const { return m_EnvCaptureCubeView; }
    uint32_t GetEnvCaptureMipCount() const { return m_EnvCaptureMipCount; }
    // Per-mip View2DArray storage view the box-downsample compute writes mip `mip`
    // into (mip >= 1; mip 0 is rendered by the capture pass, not downsampled).
    GameEngine::Rendering::TextureViewHandle GetEnvCaptureStoreView(uint32_t mip) const
    {
        return mip < m_EnvCaptureMipCount ? m_EnvCaptureStoreViews[mip] : GameEngine::Rendering::TextureViewHandle{};
    }
    // Per-mip ViewCube sampled view of exactly mip `mip` — the box-downsample's
    // SOURCE binding. The downsample must not sample through the whole-chain
    // cube view: its descriptor claims ShaderReadOnly for every mip the view can
    // reach, and the destination mip is simultaneously storage-resident in
    // GENERAL (VUID-VkDescriptorImageInfo-imageLayout-00344). A single-mip view
    // keeps the claim exactly on the subresource the render graph declared Read.
    GameEngine::Rendering::TextureViewHandle GetEnvCaptureMipSampleView(uint32_t mip) const
    {
        return mip < m_EnvCaptureMipCount ? m_EnvCaptureMipSampleViews[mip] : GameEngine::Rendering::TextureViewHandle{};
    }
    GameEngine::Rendering::TextureViewHandle GetIrradianceStoreView() const { return m_IrradianceStoreView; }
    GameEngine::Rendering::TextureViewHandle GetPrefilterStoreView(uint32_t mip) const
    {
        return mip < m_PrefilterMipCount ? m_PrefilterStoreViews[mip] : GameEngine::Rendering::TextureViewHandle{};
    }
    /// The back prefilter and irradiance cubes. A spread bake writes them over several frames while every reader
    /// samples GetPrefilterCube and GetIrradianceCube; SwapCubes then makes both the front cubes in one step.
    /// Creates them on first use: one more cube of each size. False on failure.
    bool EnsureBackCubes();
    /// The back prefilter cube, invalid before EnsureBackCubes.
    GameEngine::Rendering::TextureHandle GetPrefilterBackCube() const { return m_PrefilterBackTex; }
    /// The back irradiance cube and its storage view, invalid before EnsureBackCubes.
    GameEngine::Rendering::TextureHandle GetIrradianceBackCube() const { return m_IrradianceBackTex; }
    GameEngine::Rendering::TextureViewHandle GetIrradianceBackStoreView() const { return m_IrradianceBackStoreView; }
    /// The storage view of mip `mip` of the back prefilter cube, all six faces; invalid past the mip count.
    GameEngine::Rendering::TextureViewHandle GetPrefilterBackStoreView(uint32_t mip) const
    {
        return mip < m_PrefilterMipCount ? m_PrefilterBackStoreViews[mip] : GameEngine::Rendering::TextureViewHandle{};
    }
    /// Makes the back cubes the front cubes, and the front cubes the back cubes. Call before the frame's first
    /// reader binds a cube by handle, and after the frame that finished the back cubes executed.
    void SwapCubes();

    static constexpr uint32_t kNumCaptureFaces = 6;
    // Digest of the source inputs the irradiance/prefilter cubes were last baked
    // from. The IBL gen node skips the rebake while this matches the source's
    // current InputDigest() (static sky in an idle editor bakes once).
    uint64_t GetLastBakedDigest() const { return m_LastBakedDigest; }
    void SetLastBakedDigest(uint64_t d) { m_LastBakedDigest = d; }

    // Frames since the last bake. A whole bake waits until this reaches kIblRebakeIntervalFrames; a spread sky
    // bake takes kSpreadBakeFrames frames, which paces the next one.
    static constexpr uint32_t kIblRebakeIntervalFrames = 8;
    uint32_t GetFramesSinceBake() const { return m_FramesSinceBake; }
    void TickFramesSinceBake() { if (m_FramesSinceBake < 0xFFFFFFFFu) ++m_FramesSinceBake; }
    // Called by an environment source on each bake: restarts the throttle and counts the bake.
    void MarkBaked()
    {
        m_FramesSinceBake = 0;
        ++m_BakeCount;
    }
    // Bakes since the feature was created (any source): a capture is settled once it stops rising.
    uint64_t GetBakeCount() const { return m_BakeCount; }
    // The eye whose sky the cubes hold: its height in meters over the planet's surface and its unit up, +Y on a flat
    // planet. The cubes are on world axes; their readers take this up for the zenith. A whole bake sets both where it
    // is declared, and a spread bake where it is published, so they always describe the cubes that readers bind.
    float GetSkyBakeEyeAltitude() const { return m_SkyBakeEyeAltitude; }
    const GameEngine::Mathematics::Vector3& GetSkyBakeEyeUp() const { return m_SkyBakeEyeUp; }
    void SetSkyBakeEye(const GameEngine::Mathematics::Vector3& up, float altitudeMeters)
    {
        m_SkyBakeEyeUp = up;
        m_SkyBakeEyeAltitude = altitudeMeters;
    }
    /// The sky light keyword of an IBL color pass in view `viewId`: SkyLightFlatHeight on a flat planet; on a sphere,
    /// SkyLightSphere while the view's share of the planet light (DecideSkyLightViewShare) draws the planet variant,
    /// else None (the plain light). None without a planet. Main thread.
    GameEngine::Rendering::MaterialKeyword DecideSkyLightPassKeyword(
        GameEngine::Rendering::MaterialKeyword passKeywords, ViewRegistry& views, GameEngine::Rendering::ViewId viewId,
        uint64_t frame, double timeSeconds);
    /// The planet light's share in view `viewId`, 0 to 1: SkyLightViewPlanetShare reached by StepSkyLightViewShare (at
    /// once after a cut), or the forced light's; once per `frame` (0: each call), `timeSeconds` on the real clock.
    /// 0 without a sphere's sky light or a written ground. Main thread.
    float DecideSkyLightViewShare(ViewRegistry& views, GameEngine::Rendering::ViewId viewId, uint64_t frame,
                                  double timeSeconds);
    /// The kind of planet whose sky light the environment block holds. On a sphere a view draws the planet light
    /// or the plain light, and both variants are warmed.
    GameEngine::Rendering::SkyLightWorld GetSkyLightWorld() const;
    /// The height over the planet's radius of the ground under the camera of `viewId`, in meters. The sky system
    /// writes it each frame for each view of a spherical planet's world, on its own thread, before the declare.
    void SetSkyLightViewGround(GameEngine::Rendering::ViewId viewId, float groundAltitudeMeters);
    /// Every view of world `worldId` draws by its own rule (Automatic, the default) or with one variant. A scene load
    /// makes a new world, so the forced variant does not outlive its scene. Not saved.
    void SetSkyLightVariantOverride(SkyLightVariantOverride variantOverride, uint64_t worldId)
    {
        m_SkyLightOverride = variantOverride;
        m_SkyLightOverrideWorld = worldId;
    }
    /// The variant forced on the views of world `worldId`; Automatic when none is.
    SkyLightVariantOverride GetSkyLightVariantOverride(uint64_t worldId) const
    {
        return worldId == m_SkyLightOverrideWorld ? m_SkyLightOverride : SkyLightVariantOverride::Automatic;
    }
    /// The sky light state of `viewId` on a spherical planet, or null when the view has none (no planet, a flat
    /// planet, or no ground and no decision yet). The drawn variant is the override's when it is not Automatic.
    const SkyLightViewState* FindSkyLightView(GameEngine::Rendering::ViewId viewId) const;

    // The split-sum BRDF LUT is environment-independent, so it bakes exactly once.
    bool IsBrdfLutBaked() const { return m_BrdfLutBaked; }
    void MarkBrdfLutBaked() { m_BrdfLutBaked = true; }

  private:
    bool CreateCaptureResources(uint32_t resolution);
    void DestroyCaptureResources();
    // Creates one prefilter cube of `size` and `mipCount` mips: the texture, its sampled cube view and its
    // per-mip storage views. False on failure.
    bool CreatePrefilterCube(uint32_t size, uint32_t mipCount, GameEngine::Rendering::TextureHandle& texture,
                             GameEngine::Rendering::TextureViewHandle& cubeView,
                             GameEngine::Rendering::TextureViewHandle (&storeViews)[kMaxPrefilterMipCount]);
    // Creates one irradiance cube: the texture, its sampled cube view and its storage view. False on failure.
    bool CreateIrradianceCube(GameEngine::Rendering::TextureHandle& texture,
                              GameEngine::Rendering::TextureViewHandle& cubeView,
                              GameEngine::Rendering::TextureViewHandle& storeView);
    void DestroyIrradianceCube(GameEngine::Rendering::TextureHandle& texture,
                               GameEngine::Rendering::TextureViewHandle& cubeView,
                               GameEngine::Rendering::TextureViewHandle& storeView);
    void DestroyPrefilterCube(GameEngine::Rendering::TextureHandle& texture,
                              GameEngine::Rendering::TextureViewHandle& cubeView,
                              GameEngine::Rendering::TextureViewHandle (&storeViews)[kMaxPrefilterMipCount]);

    // The state of `viewId`, inserted on first use. The reference is valid until the next insert or erase.
    SkyLightViewState& FindOrAddSkyLightView(GameEngine::Rendering::ViewId viewId);
    // The share of the planet light for `viewId` this frame on the sphere of `scale`: the drawn share, or the
    // forced one.
    float DecideViewShare(const EnvironmentSkyLightScale& scale, ViewRegistry& views,
                          GameEngine::Rendering::ViewId viewId, uint64_t frame, double timeSeconds);
    // The share `viewId` draws this frame: the height rule's, reached at a limited rate, made once per frame and kept
    // in the view's state; 0 for a view whose ground is not written.
    float DecideDrawnShare(const EnvironmentSkyLightScale& scale, ViewRegistry& views,
                           GameEngine::Rendering::ViewId viewId, uint64_t frame, double timeSeconds);

    bool m_Initialized = false;
    GameEngine::Rendering::IDevice* m_Device = nullptr;

    GameEngine::Rendering::IBLSet m_Set;                   // irradiance + prefilter + BRDF LUT handles
    GameEngine::Rendering::SamplerHandle m_CubeSampler{};  // trilinear, clamp (cube)
    GameEngine::Rendering::SamplerHandle m_LutSampler{};   // bilinear, clamp, no mips (BRDF LUT)
    // EnvData UBO ring, one element per device frame (the scalars in it are dynamic).
    // The first IDevice::GetFrameRingDepth() elements are in use.
    GameEngine::Rendering::BufferHandle m_EnvDataBuffer[GameEngine::Rendering::IDevice::kMaxFrameRingDepth]{};
    // Unwraps the device's frame index so every element of the ring rotates. Lives
    // with the ring it indexes; UploadEnvData is its only ticker.
    GameEngine::Rendering::DeviceFrameCounter m_EnvDataFrameCounter;

    // Sky capture cube + the storage views the convolve compute writes into.
    GameEngine::Rendering::TextureHandle m_EnvCaptureTex{};            // RGBA16F cubemap, full mip chain
    GameEngine::Rendering::TextureViewHandle m_EnvCaptureCubeView{};   // ViewCube (all mips), sampled by the convolves
    // Per-mip View2DArray storage views the box-downsample compute writes (mip 1..N-1).
    GameEngine::Rendering::TextureViewHandle m_EnvCaptureStoreViews[kMaxEnvCaptureMipCount]{};
    // Per-mip ViewCube sampled views the box-downsample reads (mip 0..N-2).
    GameEngine::Rendering::TextureViewHandle m_EnvCaptureMipSampleViews[kMaxEnvCaptureMipCount]{};
    GameEngine::Rendering::TextureViewHandle m_IrradianceStoreView{};  // View2DArray, diffuse convolve writes
    // The back irradiance cube (EnsureBackCubes): its sampled cube view and its storage view.
    GameEngine::Rendering::TextureHandle m_IrradianceBackTex{};
    GameEngine::Rendering::TextureViewHandle m_IrradianceBackView{};
    GameEngine::Rendering::TextureViewHandle m_IrradianceBackStoreView{};
    GameEngine::Rendering::TextureViewHandle m_PrefilterStoreViews[kMaxPrefilterMipCount]{}; // per-mip View2DArray
    // The back prefilter cube (EnsureBackCubes): its sampled cube view and its per-mip storage views.
    GameEngine::Rendering::TextureHandle m_PrefilterBackTex{};
    GameEngine::Rendering::TextureViewHandle m_PrefilterBackView{};
    GameEngine::Rendering::TextureViewHandle m_PrefilterBackStoreViews[kMaxPrefilterMipCount]{};
    uint32_t m_EnvCaptureSize = kDefaultEnvCaptureSize;
    uint32_t m_EnvCaptureMipCount = 9;
    uint32_t m_PrefilterSize = kDefaultEnvCaptureSize;
    uint32_t m_PrefilterMipCount = 5;

    float m_IblIntensity = 1.0f;
    AmbientFloorData m_AmbientFloor{}; // default = off (zero floor); byte-identical when unset

    uint64_t m_LastBakedDigest = 0; // 0 == never baked (sentinel; sources avoid 0)
    uint32_t m_FramesSinceBake = 0xFFFFFFFFu; // saturated so the first bake is never throttled
    uint64_t m_BakeCount = 0;
    float m_SkyBakeEyeAltitude = 0.0f;
    GameEngine::Mathematics::Vector3 m_SkyBakeEyeUp{0.0f, 1.0f, 0.0f};
    bool m_BrdfLutBaked = false;

    // Each view's sky light state on a spherical planet, erased when the registry releases the view and
    // cleared when the environment block holds no spherical planet.
    FlatMap<GameEngine::Rendering::ViewId, SkyLightViewState> m_SkyLightViews;
    ScopedSubscription m_SkyLightViewReleased;
    SkyLightVariantOverride m_SkyLightOverride = SkyLightVariantOverride::Automatic;
    uint64_t m_SkyLightOverrideWorld = 0;

    std::unique_ptr<IEnvironmentSource> m_Source;
};

} // namespace Engine::Renderer
} // namespace GameEngine
