#pragma once

#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Types/FlatMap.h"

#include <array>
#include <compare>
#include <memory>
#include <optional>
#include <vector>

namespace GameEngine::Rendering
{
struct GPUInstance;
struct MeshGPUEntryBindings;
}

namespace GameEngine::Engine::Renderer::Pipeline
{
// The unwritten value of the motion target: a viewport-UV delta far outside
// any real one, with validity zero. Both consumers read it as "no exact motion
// here — reproject analytically". Mirrors GE_MOTION_VECTOR_SENTINEL
// (Shaders/Includes/motion_vector_payload.glsl) and taa_resolve.comp's
// kMVSentinel; whichever owner clears the target clears to this.
inline constexpr float kMotionVectorSentinelDelta = 100.0f;

// The format of the motion target that both lanes write.
inline constexpr Rendering::TextureFormat kMotionVectorFormat = Rendering::TextureFormat::R16G16B16A16_FLOAT;

// The formats the deforming-motion pass records with: the motion target and the view depth, one
// sample. None for a depth whose format the caller does not know.
std::optional<Rendering::PipelineFormatKey> DeformationMotionFormatKey(Rendering::TextureFormat depthFormat);

// Shared by SSR and TAA. The first consumer records the movers pass and
// publishes the texture; subsequent consumers reuse the same frame resource.
// .rg is unjittered current-minus-previous UV, .b previous raw depth, .a validity.
// Unwritten pixels carry a large motion sentinel for analytic camera fallback.
class ViewMotionVectors
{
    using BufferHandle = Rendering::BufferHandle;
    using GraphicsPipelineId = Rendering::GraphicsPipelineId;
    using ShaderMeta = Rendering::ShaderMeta;
    using DescriptorSetLayoutDesc = Rendering::DescriptorSetLayoutDesc;
    using IDevice = Rendering::IDevice;
  public:
    Rendering::RenderGraph::RGTexture Declare(ViewDeclare& d);
    // How one frame mover's motion-vector draw must be issued. The first three
    // values index the vertex stages.
    enum class MoverMotionPath : uint8_t
    {
        Rigid,    // no active palette: the instance transform is the whole motion
        Skinned,  // four influences, skinned with the current and previous palettes
        Skinned8, // eight influences (SKINNED_8): both joint and weight sets
        Skip,     // palette-active but not exactly drawable this frame
    };

    // `vertexFlags` is the mesh bucket's core vertex layout, `paletteActive`
    // whether the instance has a live bone palette this frame, `bindings` the
    // mesh's bound vertex streams. `skinnedStaged` and `skinned8Staged` tell
    // whether the four- and eight-influence stages are loaded.
    static MoverMotionPath ClassifyMoverMotionPath(Rendering::VertexAttributeFlags vertexFlags,
                                                   bool paletteActive,
                                                   const Rendering::MeshGPUEntryBindings& bindings,
                                                   bool skinnedStaged, bool skinned8Staged);

    // Whether a view's motion vectors include the frame mover `instance`. An instance the
    // view's color passes leave out (shadows-only; in the Scene View, hidden by its eye:
    // `dropEditorHidden`, ViewDesc::DropsEditorHidden) has no pixels to move; an instance of
    // another world is not in the view. `viewWorldKey` 0 accepts every world. The movers pass
    // and TAA's mover census both ask this, so they agree on what moves in a view.
    static bool DrawsMover(const Rendering::GPUInstance& instance, uint32_t viewWorldKey,
                           bool dropEditorHidden);

    // Whether the view draws content that moved this frame: a drawn mover of the view's world
    // (DrawsMover), or motion without an instance or an epoch (RenderServices::HasUnversionedMotion).
    // History validation uses this conservative superset of the motion-vector pass's movers.
    static bool ViewHasMovers(const RenderServices& rs, Rendering::ViewId viewId,
                              uint64_t worldId);

  private:
    // One motion-vector vertex stage (rigid, skinned or skinned8): its SPIR-V,
    // its reflection and its set-0 layout. Each stage has its own pipelines
    // and descriptor set.
    struct MoverStage
    {
        std::vector<uint8_t> VertexSpv;
        std::unique_ptr<ShaderMeta> Meta;
        DescriptorSetLayoutDesc Set0Layout{};
        bool WarnedUnstaged = false;
        bool WarnedBindingMismatch = false;
    };
    static constexpr size_t kMoverStageCount = 3;

    bool EnsureLoaded(IDevice* device);
    void LoadSkinnedStage(IDevice* device, MoverMotionPath path);
    GraphicsPipelineId GetOrCreateMVPipeline(IDevice* device, uint32_t strideBytes,
                                             MoverMotionPath path);
    MoverStage& Stage(MoverMotionPath path) { return m_Stages[static_cast<size_t>(path)]; }
    std::vector<uint8_t> m_MVFragmentSpv;
    std::array<MoverStage, kMoverStageCount> m_Stages{}; // indexed by MoverMotionPath
    struct MVPipelineKey
    {
        uint32_t StrideBytes = 0;
        MoverMotionPath Path = MoverMotionPath::Rigid;

        auto operator<=>(const MVPipelineKey&) const = default;
    };
    // One graphics PSO per (core-vertex-stream stride, path) pair. The
    // position-only vertex input differs across mesh buckets only by stride.
    FlatMap<MVPipelineKey, GraphicsPipelineId> m_MVPipelines;
};
} // namespace GameEngine::Engine::Renderer::Pipeline
