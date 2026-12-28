#pragma once

#include "Engine/Rendering/Pipeline/Nodes/ClearColorBackdrop.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "Types/FlatMap.h"

#include <optional>
#include <string>

namespace GameEngine::Rendering
{
struct SkyViewLutEye;
} // namespace GameEngine::Rendering

// Explicit imports from the Rendering module (CodingStyle: no namespace-scope using-directives in headers).
namespace GameEngine::Engine::Renderer
{
using ::GameEngine::Rendering::BufferHandle;
using ::GameEngine::Rendering::IDevice;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
class SkyRenderNode final : public IRenderPipelineNode
{
  public:
    ~SkyRenderNode() override;
    const char* GetTypeName() const override { return "SkyRender"; }

    bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) override;
    void Declare(RenderPipelineInstance& instance, const PipelineDeclareContext& ctx) override;
    void DeclareForView(ViewDeclare& d) override;
    // Asks for the LUT pipelines of an atmosphere sky, the horizon ring mean pipeline when the frame declares its
    // pass, and the pipeline of the sky draw.
    void RequestPipelinesAhead(const ViewPipelinesAhead& ahead) override;

    /// Publishes for targetViewId a copy of uploadedParams with the sky horizon mean in it.
    static void PatchHeightFogParamsWithSkyHorizonMean(ViewDeclare& d, Rendering::ViewId targetViewId,
                                                       const PipelineBufferBindingRG& uploadedParams);

  private:
    void RebuildPassNames(const std::string& pipelineName);

    // Build the five transient descriptor set descs once from the renderer's
    // reflected binding slots. Cached as members so the per-frame execute
    // callbacks never heap-allocate a bindings vector (the property the old
    // static Get*DSD() helpers preserved).
    void EnsureDescriptorSetDescs(const Rendering::SkyRenderer& renderer);

    // The height fog's sky fill for one view: whether the sky and the stars draw their height fog
    // variants, and the buffers and the sampler those bind.
    struct SkyHeightFog
    {
        bool Active = false;
        PipelineBufferBindingRG ViewParams{};
        PipelineBufferBindingRG Params{};
        Rendering::SamplerHandle BackdropSampler{};
    };
    // Active when the view's height fog is active (HeightFogPassKeyword), the variants were built and
    // the view's graph published the ViewParams and HeightFogParams buffers.
    static SkyHeightFog ResolveSkyHeightFog(ViewDeclare& d, const Rendering::SkyRenderer& renderer);

    // Bakes the camera's sky-view LUT, which the sky draws, for `settings` and `eye`, then stamps
    // their digest on it.
    void RecordCameraSkyViewLut(Rendering::RenderGraph::RGContext& passCtx, Rendering::SkyRenderer& renderer,
                                const Rendering::SkySettings& settings, const Rendering::SkyViewLutEye& eye) const;
    // Bakes the sky-view LUT `lut` for `settings` with the sky UBO at `skyBuffer` + `skyOffset`, which
    // holds the LUT's eye. Returns false when nothing was dispatched.
    bool RecordSkyViewLut(Rendering::RenderGraph::RGContext& passCtx, Rendering::SkyRenderer& renderer,
                          const Rendering::SkySettings& settings, Rendering::TextureHandle lut,
                          Rendering::BufferHandle skyBuffer, uint64_t skyOffset) const;
    // Computes the horizon ring mean of `backdropTex` into `meanBuffer`, then commits `contentKey` when
    // the camera sky-view LUT holds `cameraSkyViewDigest` (always when it is empty).
    void RecordSkyHorizonMean(Rendering::RenderGraph::RGContext& passCtx, Rendering::SkyRenderer& renderer,
                              Rendering::RenderGraph::RGBuffer meanBuffer, uint64_t contentKey,
                              std::optional<uint64_t> cameraSkyViewDigest, Rendering::TextureHandle backdropTex,
                              Rendering::SamplerHandle backdropSampler, Rendering::BufferHandle paramsBuffer,
                              uint64_t paramsOffset) const;
    // Declares the sky irradiance table's dispatch into a readback slot when the atmosphere changed.
    void DeclareSkyIrradianceTable(const PipelineDeclareContext& ctx, Rendering::SkyRenderer& renderer,
                                   const Rendering::AtmosphereParametersGPU& scattering, uint64_t atmosphereDigest,
                                   Rendering::RenderGraph::RGTexture trans, Rendering::RenderGraph::RGTexture multiscatter);
    // Declares the single-workgroup horizon ring mean compute pass when the backdrop changed.
    // cameraSkyViewDigest: the digest the camera sky-view LUT must hold for the pass to commit its key;
    // none for a backdrop that is not that LUT.
    void DeclareSkyHorizonMean(const PipelineDeclareContext& ctx, Rendering::SkyRenderer& renderer,
                               Rendering::RenderGraph::RGTexture backdropRg, Rendering::TextureHandle backdropTex,
                               Rendering::SamplerHandle backdropSampler, uint64_t digest,
                               std::optional<uint64_t> cameraSkyViewDigest, float azimuthOffsetRadians,
                               bool averageAlongRow);

    Rendering::BufferHandle GetOrCreatePerViewSkyUBO(Rendering::IDevice* dev, uint32_t viewKey, uint32_t slot);
    void RecordStars(Rendering::RenderGraph::RGContext& passCtx, Rendering::SkyRenderer& renderer, uint32_t viewKey,
                     uint32_t vpX, uint32_t vpY, uint32_t vpW, uint32_t vpH, const PipelineBufferBindingRG& exposure,
                     const PipelineBufferBindingRG& compensation, uint32_t starCount, uint32_t instanceCount,
                     const SkyHeightFog& fog);

    std::string m_Id;
    std::string m_Json;

    std::string m_OutputRef = Names::View::Color;

    // Cached pass names for frame-scope passes
    std::string m_CachedPipelineName;
    std::string m_TransmittancePassName;
    std::string m_MultiscatterPassName;
    std::string m_SkyViewLutPassName;
    std::string m_SkyHorizonMeanPassName;
    std::string m_SurfaceSkyViewLutPassName;
    std::string m_SkyIrradianceTablePassName;

    // Per-view sky UBOs to avoid multi-view overwrites on shared buffers.
    static constexpr uint32_t kMaxFrameSlots = Rendering::IDevice::kMaxSupportedFramesInFlight;
    struct PerViewUBOs
    {
        Rendering::BufferHandle skyUBO[kMaxFrameSlots] = {};
    };
    FlatMap<uint32_t, PerViewUBOs> m_PerViewUBOs;

    Rendering::IDevice* m_Device = nullptr;
    bool m_WarnedNoComponent = false;

    // The background of a view whose sky draws nothing: its clear colour at the frame's pre-exposure.
    ClearColorBackdrop m_ClearColorBackdrop;

    // The LUT passes' transient descriptor set descs, built once from reflected binding slots. The
    // sky and star passes bind the renderer's (SkyRenderer::GetSkyRenderSetDesc).
    bool m_DescriptorSetDescsBuilt = false;
    Rendering::DescriptorSetDesc m_TransmittanceDSD;
    Rendering::DescriptorSetDesc m_MultiscatterDSD;
    Rendering::DescriptorSetDesc m_SkyViewLutDSD;
    Rendering::DescriptorSetDesc m_SkyHorizonMeanDSD;
    Rendering::DescriptorSetDesc m_SkyIrradianceTableDSD;
};

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
