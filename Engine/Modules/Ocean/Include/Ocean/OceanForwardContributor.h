#pragma once

#include "Engine/Rendering/DrawBindings.h"
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/DrawCommandProducer.h"
#include "Ocean/OceanSurfaceMaterial.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Types/FlatMap.h"
#include "Types/ScopedSubscription.h"
#include "Types/Types.h"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{
class Material;
class RenderServices;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Rendering
{
class IDevice;
} // namespace GameEngine::Rendering

namespace GameEngine::Ocean
{

class OceanRenderFeature;

// Builds the ocean surface draw as a unified forward DrawCommand.
// Compiles the ocean material (ocean_vertex_modifier.glsl + ocean_surface.glsl)
// through the standard adapter pipeline, then builds one instanced grid draw per
// view with the per-frame OceanParamsBuffer forwarded on set 2 via DrawBindings.
// Owned by OceanRenderFeature. NOT a registered forward producer: the sole
// caller is OceanRenderNode, via OceanRenderFeature::BuildSurfaceCommandForView
// per view — nothing here reaches RenderServices::RegisterForwardEmit, which is
// why idle-recompute elision pins on OceanRenderFeature::WritesDynamicDepth
// rather than the producer registry, and why reflection probes exclude the
// ocean (see the constructor note).
class OceanForwardContributor final
{
public:
    OceanForwardContributor(OceanRenderFeature& feature,
                            Engine::Renderer::RenderServices& renderServices);
    // Destroys the fallback cascade texture and sampler on the device that made them.
    ~OceanForwardContributor();

    // Builds the surface draw. Every DYNAMIC sim cascade the command binds is
    // also RG-imported (when a frame stream is active) so the consuming pass
    // can declare the sampled reads (the bind alone forms no producer->consumer
    // edge): the Ocean node passes outSampledCascades through to
    // AddForwardCommandPassForView. The span points into
    // per-view scratch — valid until the next BuildForwardCommand for the same
    // view. Static textures (caustics, user assets, IBL) are excluded: they
    // rest in ShaderResource and are never graph-written.
    // `passKeywords` are the keywords of the pass the surface draws in: those among
    // kOceanSurfacePassKeywords pick the material registration. `passFormats` is the format key that pass
    // draws with, empty when it is not known before the record. A sea with holes draws the clipped program and
    // every other sea the open one. Both build off the calling thread ahead of their use. While the needed one
    // builds, the surface draws the other.
    bool BuildForwardCommand(Engine::Renderer::ForwardEmitContext& ctx,
                             ::GameEngine::Rendering::MaterialKeyword passKeywords,
                             const std::optional<::GameEngine::Rendering::PipelineFormatKey>& passFormats,
                             Engine::Renderer::DrawCommand& outCommand,
                             std::span<const ::GameEngine::Rendering::RenderGraph::RGTexture>*
                                 outSampledCascades = nullptr);

    // Asks the device for the surface pipelines that BuildForwardCommand binds for `viewId` in a pass
    // with `passKeywords` and the attachments of `formats`: the program the sea needs now and, on a device that
    // builds requests off the calling thread, the other one. Returns true when it asked for the needed one.
    bool RequestSurfacePipeline(::GameEngine::Rendering::ViewId viewId,
                                ::GameEngine::Rendering::MaterialKeyword passKeywords,
                                const ::GameEngine::Rendering::PipelineFormatKey& formats);

    // Asks the device for the surface pipeline that the last BuildForwardCommand for `viewId` bound, at
    // the attachments of `formats`. With no build dispatcher, the device builds it inline. Returns true
    // when it asked: the surface drew into the view in a pass without the reflection slices.
    bool RequestBoundSurfacePipeline(::GameEngine::Rendering::ViewId viewId,
                                     const ::GameEngine::Rendering::PipelineFormatKey& formats);

private:
    friend struct OceanForwardContributorTestAccess;
    struct ViewScratch;
    // The view's draw scratch, made on first use and erased when the view is released.
    ViewScratch& ScratchForView(::GameEngine::Rendering::ViewId viewId);
    // Frees the released view's scratch (ViewRegistry::RegisterViewReleased).
    void ReleaseView(::GameEngine::Rendering::ViewId viewId);
    // The gates of BuildForwardCommand that hold without a frame: true when the surface draws into `viewId`.
    // False for a view without a camera.
    bool DrawsSurfaceInto(::GameEngine::Rendering::ViewId viewId) const;
    // The camera of `viewId` in the view registry; null for a view without one.
    const ::GameEngine::Rendering::CameraData* ViewCamera(::GameEngine::Rendering::ViewId viewId) const;
    // True when the surface draw of this frame binds the clip cascade: the bake is ready, the authored toggle is
    // on and a clip source exists.
    bool BindsClipCascade() const;
    // The program that draws the sea's holes this frame.
    OceanSurfaceProgram NeededProgram() const;

    // The material of one program and its pipeline for the clipmap vertices, invalid while the material has no
    // base pipeline. The material is null when its registration failed.
    struct SurfaceDraw
    {
        Engine::Renderer::Material* Material = nullptr;
        ::GameEngine::Rendering::GraphicsPipelineId Pipeline{};
    };
    // The draw of `program`. The material registers on first use (EnsureMaterial).
    SurfaceDraw SurfaceDrawOf(::GameEngine::Rendering::IDevice& device,
                              ::GameEngine::Rendering::MaterialKeyword passKeywords, OceanSurfaceProgram program,
                              bool twoSided, bool compileOnWorker);
    // The draw that this frame binds: `program`'s, or the other program's while the pipeline of `program` builds for
    // `passFormats`. It asks the device for both. With neither one built it is `program`'s, which the record builds.
    SurfaceDraw ChooseSurfaceDraw(::GameEngine::Rendering::IDevice& device, ViewScratch& scratch,
                                  ::GameEngine::Rendering::MaterialKeyword passKeywords, OceanSurfaceProgram program,
                                  bool twoSided,
                                  const std::optional<::GameEngine::Rendering::PipelineFormatKey>& passFormats);
    // The clipmap-vertex variant of the base pipeline of registration `index`, culled or two-sided. Invalid while
    // the material has no base pipeline.
    ::GameEngine::Rendering::GraphicsPipelineId SurfacePipelineId(::GameEngine::Rendering::IDevice& device,
                                                                  const Engine::Renderer::Material& material,
                                                                  size_t index, bool twoSided);

    // The material of `program` for a pass with `passKeywords`, registered on first use with the pass
    // keywords among kOceanSurfacePassKeywords. With `compileOnWorker` the first registration compiles
    // its base pipeline on a worker (MaterialSystem::BaseCompileMode::Async), and the material has no
    // pipeline until the publish lands. Null when the registration failed.
    Engine::Renderer::Material* EnsureMaterial(::GameEngine::Rendering::MaterialKeyword passKeywords,
                                               OceanSurfaceProgram program, bool compileOnWorker);

    OceanRenderFeature& m_Feature;
    Engine::Renderer::RenderServices& m_RenderServices;
    // The surface registrations, one per subset of kOceanSurfacePassKeywords and program, indexed by
    // OceanSurfaceRegistrationIndex.
    static constexpr size_t kMaterialCount = kOceanSurfaceRegistrationCount;
    Engine::Renderer::Material* m_Materials[kMaterialCount]{};
    bool m_MaterialInitAttempted[kMaterialCount]{};

    // Lazy-interned pipeline variants for the ocean's vec2 grid-pos vertex layout, per material:
    // [material][sided], sided 0 = one-sided above water, 1 = two-sided underwater. Keeping both
    // avoids quad-view cameras repeatedly replacing one shared pipeline variant.
    ::GameEngine::Rendering::GraphicsPipelineId m_OceanPipelineIds[kMaterialCount][2]{};
    uint32_t m_PipelineMaterialVersions[kMaterialCount]{};

    // 1x1 zeroed cascade-array stand-in for uOceanDisplacement / uOceanFoam when
    // their sims are unavailable. The compat shader profile declares exactly
    // these two cascade textures, and WebGPU refuses a bind group with any
    // declared entry unwritten — the availability flags in OceanParamsBuffer
    // already gate all sampling, so the content is never read meaningfully.
    ::GameEngine::Rendering::TextureHandle m_FallbackCascade{};
    ::GameEngine::Rendering::SamplerHandle m_FallbackCascadeSampler{};
    // The device that made the fallback pair; null until the first EnsureFallbackCascade.
    ::GameEngine::Rendering::IDevice* m_FallbackCascadeDevice = nullptr;
    bool EnsureFallbackCascade(::GameEngine::Rendering::IDevice& device);

    // Per-view scratch keeps DrawCommand span-typed fields valid until the
    // per-view forward pass consumes them (the forward-contributor scratch pattern).
    struct ViewScratch
    {
        std::vector<Engine::Renderer::DrawBindings::BufferEntry> Buffers;
        std::vector<Engine::Renderer::DrawBindings::TextureEntry> Textures;
        std::vector<::GameEngine::Rendering::RenderGraph::RGTexture> SampledRG;
        // The surface pipeline of the last draw, invalid when that pass had the reflection slices.
        ::GameEngine::Rendering::GraphicsPipelineId SurfacePipeline{};
        // The pipeline of the program that the view does not need, and its format key, as last asked for ahead.
        ::GameEngine::Rendering::GraphicsPipelineId AheadPipeline{};
        ::GameEngine::Rendering::PipelineFormatKey AheadFormats{};
    };
    FlatMap<::GameEngine::Rendering::ViewId, ViewScratch> m_Scratch;
    // Erases a view's scratch when the view is released.
    ScopedSubscription m_ViewReleased;
};

} // namespace GameEngine::Ocean
