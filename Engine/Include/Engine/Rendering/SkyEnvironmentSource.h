#pragma once

#include "Engine/Rendering/IEnvironmentSource.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h" // GraphicsPipelineId, ComputePipelineId
#include "Rendering/Core/RenderGraph/RGFrame.h" // RGContext
#include "Rendering/Core/RenderGraph/RGSpreadBake.h"
#include "Rendering/Sky/SkySettings.h"

#include <cstdint>
#include <optional>

namespace GameEngine::Rendering
{
enum class SkyViewLut : uint8_t;
}

namespace GameEngine
{
namespace Rendering
{
class IDevice;
} // namespace Rendering

namespace Engine::Renderer
{
class RenderServices;
class SkyRenderFeature;
class ImageBasedLightingFeature;

struct SkyEnvironmentProbeOverrides
{
    float Intensity = 1.0f;
    float ExposureEV = 0.0f;
    float RotationRadians = 0.0f;
    float LowerHemisphereDarkness = 1.0f;
};

// Captures the atmospheric dynamic sky into the IBL feature's environment cube,
// then convolves it into the diffuse irradiance cube + the GGX-prefiltered
// specular cube so metals and dielectrics reflect the SAME sky the user sees.
// The capture samples the renderer's atmospheric sky-view LUT (scattering +
// multiscatter) and composites the shared ground/night blend, minus the bright
// discs (sun/moon/stars) so the prefilter never fireflies. The first concrete
// IEnvironmentSource; future HDRI / probe / baked sources fill the same cubes
// through this same contract, after which the source-agnostic convolve passes can
// be hoisted out of here.
//
// InputDigest hashes exactly the sun + atmosphere inputs the sky-view LUT + the
// ground/night composite consume, so the bake only re-runs when the sky actually
// changes (a static sky in an idle editor bakes once).
class SkyEnvironmentSource final : public IEnvironmentSource
{
  public:
    explicit SkyEnvironmentSource(RenderServices& services) : m_Services(&services) {}

    const char* Name() const override { return "SkyEnvironmentSource"; }
    EnvironmentSourceIdentity Identity() const override { return {EnvironmentSourceKind::Sky}; }
    uint64_t InputDigest() const override;
    bool HasActiveContent() const override { return HasActiveSky(); }
    float IblIntensity() const override;
    float LowerHemisphereDarkness() const override;
    EnvironmentAmbientGradientTint AmbientGradientTint() const override;
    /// Under the procedural sky, flat or spherical, once the sky irradiance table has landed: the table
    /// in the cubes' units. Else the cubes as they are.
    EnvironmentSkyLightScale SkyLightScale() const override;
    void ScheduleBake(const EnvironmentBakeContext& ctx) override;
    /// Swaps in both cubes of a spread bake whose every step executed, with their eye, and records the bake.
    void PublishFinishedBake(ImageBasedLightingFeature& feature) override;

    /// The frames of a spread bake (every bake after the first), one step a frame: the captures and mips, one
    /// face prefilter a frame, then the diffuse convolve. The next frame publishes both cubes together. Each
    /// frame declares every step's passes, idle when not due (RGSpreadBake), so a moving sun compiles no graph.
    static constexpr uint32_t kSpreadBakeFrames = 8;

    // Digest of the sky state that the LUT the capture samples holds now (SkyRenderer::LightingSkyViewLut;
    // 0 before its first compute). The LUT can lag the live settings by a frame, so a digest-driven
    // capture folds this in and bakes again when the LUT catches up.
    uint64_t MaterializedLutDigest() const;

    void SetProbeOverrides(const SkyEnvironmentProbeOverrides& overrides);
    void ClearProbeOverrides();
    bool HasProbeOverrides() const { return m_ProbeOverrides.has_value(); }

    // faceFilter: UINT32_MAX declares all six faces; a face index declares only
    // that face (probe time-slicing bakes one face per frame).
    bool ScheduleCaptureFacesOnly(const EnvironmentBakeContext& ctx, const char* passPrefix,
                                  int32_t phase,
                                  uint32_t faceFilter = UINT32_MAX);

  private:
    friend struct SkyEnvironmentSourceTestAccess;

    SkyRenderFeature* GetSky() const;
    bool HasActiveSky() const;
    GameEngine::Rendering::SkySettings GetEffectiveSettings() const;
    // Intern the capture graphics pipeline + the two convolve compute pipelines
    // and load their SPIR-V (once). Returns false until all are available.
    bool EnsurePipelines(GameEngine::Rendering::IDevice& device,
                         const ImageBasedLightingFeature& feature);

    // Per-pass execute bodies (record into the pass's command list). Each returns true when it recorded its draw
    // or its dispatches, and false when it recorded none (for example, no pipeline).
    // Per-face capture UBO allocs, written into the frame upload ring at
    // declaration (SkyUBO block + AtmosphereUBO block). The ring guarantees
    // no aliasing across in-flight frames — replaces the old per-(face,
    // frame-slot) persistent buffer ring on ImageBasedLightingFeature.
    struct CaptureFaceUploads
    {
        GameEngine::Rendering::BufferHandle SkyBuffer{};
        uint64_t SkyOffset = 0;
        GameEngine::Rendering::BufferHandle AtmoBuffer{};
        uint64_t AtmoOffset = 0;
        bool Valid() const { return SkyBuffer.IsValid() && AtmoBuffer.IsValid(); }
    };
    // Fill both capture UBO blocks for `face` into the frame upload ring. The cubes are on world axes and
    // hold the sky of the eye whose unit up is `eyeUp`. Called at declaration; the returned allocs ride
    // the exec closure.
    CaptureFaceUploads AllocCaptureFaceUploads(GameEngine::Rendering::RenderGraph::RGFrame& frame, uint32_t face,
                                               const Mathematics::Vector3& eyeUp) const;
    // `skyViewLut` is the sky-view LUT the face samples, the one the pass imported at
    // declaration (SkyRenderer::LightingSkyViewLut).
    bool RecordCaptureFace(GameEngine::Rendering::RenderGraph::RGContext& ctx,
                           ImageBasedLightingFeature& feature,
                           const CaptureFaceUploads& uploads,
                           GameEngine::Rendering::RenderGraph::RGTexture skyViewLut) const;
    // Box-downsample the env cube's mip `dstMip` from `dstMip - 1`. Run for each
    // mip 1..N-1 after the capture renders mip 0, so the convolve/prefilter read a
    // pre-blurred chain (kills the residual horizon-glow banding).
    bool RecordMipDownsample(GameEngine::Rendering::RenderGraph::RGContext& ctx,
                             ImageBasedLightingFeature& feature, uint32_t dstMip) const;
    // Convolves the env cube into `store`, the storage view of an irradiance cube.
    bool RecordDiffuseConvolve(GameEngine::Rendering::RenderGraph::RGContext& ctx,
                               ImageBasedLightingFeature& feature,
                               GameEngine::Rendering::TextureViewHandle store) const;
    // Prefilters the faces faceBase .. faceBase + faceCount - 1 of each mip into `mipStores`, the storage view of
    // each prefilter mip (GetPrefilterMipCount entries).
    bool RecordSpecularPrefilter(GameEngine::Rendering::RenderGraph::RGContext& ctx,
                                 ImageBasedLightingFeature& feature,
                                 const GameEngine::Rendering::TextureViewHandle* mipStores, uint32_t faceBase,
                                 uint32_t faceCount) const;

    // The state of a spread bake between its frames.
    struct SpreadBake
    {
        GameEngine::Rendering::RenderGraph::RGSpreadBake Clock{};
        uint64_t Digest = 0;  // the digest at the first step; the publish records it as baked
        Mathematics::Vector3 EyeUp{0.0f, 1.0f, 0.0f}; // the eye of the first step; every face captures it
        float EyeAltitude = 0.0f;
        bool LutMissed = false; // set at execution by a capture whose sky-view LUT its frame did not write
        // The passes of the due steps, counted at declaration, and those of them that recorded their work, counted
        // at execution. A frame that was not executed and a pass without a pipeline leave a difference.
        uint32_t PassesDue = 0;
        uint32_t PassesRun = 0;
        bool AwaitsPublish = false; // the last step was declared, and PublishFinishedBake has not run since
        bool EveryPassRan() const { return PassesRun == PassesDue; }
    };
    // The textures a face capture reads and writes, imported into one frame.
    struct CaptureTargets
    {
        GameEngine::Rendering::RenderGraph::RGTexture EnvCube{};
        GameEngine::Rendering::RenderGraph::RGTexture SkyView{};
        GameEngine::Rendering::RenderGraph::RGTexture TransLut{};
    };
    CaptureTargets ImportCaptureTargets(GameEngine::Rendering::RenderGraph::RGFrame& frame,
                                        const ImageBasedLightingFeature& feature) const;
    GameEngine::Rendering::RenderGraph::RGTexture ImportIrradianceCube(GameEngine::Rendering::RenderGraph::RGFrame& frame,
                                                                       const ImageBasedLightingFeature& feature) const;
    // Declares the capture of `face` into mip 0 of the env cube, with the sky of the eye whose unit up is
    // `eyeUp`; idle unless `due`. With `spread` set, it counts the pass there, and the execution records whether
    // the face sampled a LUT its frame wrote.
    void DeclareCaptureFace(GameEngine::Rendering::RenderGraph::RGFrame& frame, ImageBasedLightingFeature& feature,
                            const CaptureTargets& targets, const char* name, int32_t phase, uint32_t face,
                            const Mathematics::Vector3& eyeUp, bool due, SpreadBake* spread) const;
    // Declares the env cube's mip chain, one pass a mip; idle unless `due`. `async` asks for the async compute
    // queue. With `spread` set, it counts the passes there.
    void DeclareEnvMips(GameEngine::Rendering::RenderGraph::RGFrame& frame, ImageBasedLightingFeature& feature,
                        GameEngine::Rendering::RenderGraph::RGTexture envCube, bool async, bool due,
                        SpreadBake* spread) const;
    // Declares the diffuse convolve of the env cube into `irrCube`, whose storage view is `store`; idle unless
    // `due`. With `spread` set, it counts the pass there.
    void DeclareDiffuseConvolve(GameEngine::Rendering::RenderGraph::RGFrame& frame, ImageBasedLightingFeature& feature,
                                GameEngine::Rendering::RenderGraph::RGTexture envCube,
                                GameEngine::Rendering::RenderGraph::RGTexture irrCube,
                                GameEngine::Rendering::TextureViewHandle store, bool async, bool due,
                                SpreadBake* spread) const;
    // Starts a spread bake of `digest` on the eye the lighting LUT holds now.
    void StartSpreadBake(uint64_t digest);
    // Declares the shape of a spread bake: every pass of every step, idle unless its step is due this frame.
    // Then moves the clock on.
    void DeclareSpreadShape(const EnvironmentBakeContext& ctx);
    // Declares the whole bake of `digest` in one frame.
    void DeclareWholeBake(const EnvironmentBakeContext& ctx, uint64_t digest);
    // True when the LUT `lut` holds at execution the digest `heldDigest` it held at declaration.
    bool IsLutWritten(GameEngine::Rendering::SkyViewLut lut, uint64_t heldDigest) const;
    // Records the bake of `digest` as done: `digest` when its captures sampled LUTs their frames wrote, else 0,
    // so the next bake the throttle allows runs.
    static void RecordBaked(ImageBasedLightingFeature& feature, uint64_t digest, bool lutsWritten);

    SpreadBake m_Spread{};

    RenderServices* m_Services = nullptr;
    std::optional<SkyEnvironmentProbeOverrides> m_ProbeOverrides{};

    GameEngine::Rendering::GraphicsPipelineId m_CapturePipelineId{};
    GameEngine::Rendering::ComputePipelineId m_MipDownsamplePipelineId{};
    GameEngine::Rendering::ComputePipelineId m_DiffusePipelineId{};
    GameEngine::Rendering::ComputePipelineId m_SpecularPipelineId{};
    uint32_t m_PipelineCaptureResolution = 0;
    uint32_t m_PipelinePrefilterMipCount = 0;
    bool m_PipelinesReady = false;
};

} // namespace Engine::Renderer
} // namespace GameEngine
