#pragma once

#include "Rendering/Camera/CameraTypes.h"                // ViewId
#include "Rendering/Core/Device.h"                        // PipelineDesc, DescriptorSetLayoutDesc
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"  // GraphicsPipelineId
#include "Rendering/Core/RenderGraph/RGFrame.h"           // RGTexture
#include "Rendering/Core/RenderGraph/RGFrameStamp.h"
#include "Types/FlatMap.h"
#include "Types/ScopedSubscription.h"

#include <cstdint>
#include <string>

namespace GameEngine::Rendering
{
class IDevice;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{
namespace Pipeline
{
struct ViewDeclare;
} // namespace Pipeline

/// Copies a view's scene colour into a sampleable texture that a later pass of the same view refracts. One texture
/// per view, destroyed when the view is released; render thread only. A multisampled source is resolved. A consumer
/// binds the texture and reads its graph id (DeclareForView's return, or GetGrabTextureRG) to order after the copy.
class SceneColorGrab
{
public:
    /// @param debugName The name of the passes, and the stem of each view's texture and graph import.
    explicit SceneColorGrab(std::string debugName);
    ~SceneColorGrab();
    SceneColorGrab(const SceneColorGrab&) = delete;
    SceneColorGrab& operator=(const SceneColorGrab&) = delete;

    /// Records the grab of `source` for the declaring view: a copy, or a resolve when `source` is multisampled.
    /// @return The graph id of the view's grab in this frame, or an invalid id when the grab declines (no device,
    ///         no source, an empty render extent, or a shader package that did not load).
    ::GameEngine::Rendering::RenderGraph::RGTexture DeclareForView(
        Pipeline::ViewDeclare& d, ::GameEngine::Rendering::RenderGraph::RGTexture source);

    /// Requests the pipeline that DeclareForView records for a source with the single colour attachment of
    /// `source`: the resolve for a multisampled source, else the copy. The device builds it off this thread.
    void RequestPipeline(::GameEngine::Rendering::IDevice& device,
                         const ::GameEngine::Rendering::PipelineFormatKey& source);

    /// After an in-place device rebuild: every grab texture and the sampler died with the old device. Forgets
    /// them without destroying them; the next DeclareForView of each view makes them again.
    void OnDeviceRebuilt();

    /// The view's grab texture when the view grabbed in `frame`, else an invalid handle.
    ::GameEngine::Rendering::TextureHandle GetGrabTexture(
        ::GameEngine::Rendering::ViewId view, const ::GameEngine::Rendering::RenderGraph::RGFrame& frame) const;
    /// The graph id of the view's grab when the view grabbed in `frame`, else an invalid id.
    ::GameEngine::Rendering::RenderGraph::RGTexture GetGrabTextureRG(
        ::GameEngine::Rendering::ViewId view, const ::GameEngine::Rendering::RenderGraph::RGFrame& frame) const;
    /// True when the view's grab in `frame` resolved a multisampled source with the matching view depth.
    bool IsDepthMatched(::GameEngine::Rendering::ViewId view,
                        const ::GameEngine::Rendering::RenderGraph::RGFrame& frame) const;
    /// The linear-clamp sampler a consumer samples the grab with.
    ::GameEngine::Rendering::SamplerHandle GetSampler() const { return m_Sampler; }

private:
    struct ViewGrab
    {
        ::GameEngine::Rendering::TextureHandle Texture;
        // The texture's debug name and the graph import's name.
        std::string Name;
        uint32_t Width = 0;
        uint32_t Height = 0;
        uint32_t Format = 0;
        // The graph frame the grab was recorded in; Graph is valid only in that frame.
        ::GameEngine::Rendering::RenderGraph::RGFrameStamp Ready;
        ::GameEngine::Rendering::RenderGraph::RGTexture Graph;
        bool DepthMatched = false;
    };

    // The view's grab when it was recorded in `frame`, else null.
    const ViewGrab* FindReady(::GameEngine::Rendering::ViewId view,
                              const ::GameEngine::Rendering::RenderGraph::RGFrame& frame) const;

    // Lazily loads the copy pipeline (Shaders/copy.shaderpkg). Returns false when the package is missing.
    bool EnsureCopyPipeline(::GameEngine::Rendering::IDevice& device);
    // Lazily loads the resolve pipeline (Shaders/scene_grab_resolve.shaderpkg). Returns false when it is missing.
    bool EnsureResolvePipeline(::GameEngine::Rendering::IDevice& device);
    // Makes the view's texture again when the extent or the format changes, and the sampler once.
    bool EnsureTexture(::GameEngine::Rendering::IDevice& device, ViewGrab& grab, uint32_t width, uint32_t height,
                       uint32_t format);
    // Records the resolve of the multisampled `source` into `target`. Returns true when the view depth matched.
    bool DeclareResolve(Pipeline::ViewDeclare& d, ::GameEngine::Rendering::RenderGraph::RGTexture source,
                        ::GameEngine::Rendering::RenderGraph::RGTexture target);
    // Destroys the released view's texture and forgets the view.
    void ReleaseView(::GameEngine::Rendering::ViewId view);

    std::string m_DebugName;
    // Stable backing for the const char* names of the pipeline descs, the sampler and the passes.
    std::string m_CopyLayoutName;
    std::string m_CopyPipelineName;
    std::string m_ResolveLayoutName;
    std::string m_ResolvePipelineName;
    std::string m_ResolvePassName;
    std::string m_SamplerName;
    std::string m_SettleName;

    ::GameEngine::Rendering::IDevice* m_Device = nullptr;
    ::GameEngine::Rendering::SamplerHandle m_Sampler;
    // A pointer or a reference to an element is never kept across an insert: an insert moves the elements.
    FlatMap<::GameEngine::Rendering::ViewId, ViewGrab> m_Grabs;
    // Made at the first declare; erases a view's grab when the view is released.
    ScopedSubscription m_ViewReleased;

    ::GameEngine::Rendering::PipelineDesc m_CopyPipeline{};
    ::GameEngine::Rendering::GraphicsPipelineId m_CopyPipelineId{};
    ::GameEngine::Rendering::DescriptorSetLayoutDesc m_CopyLayout{};
    bool m_CopyLoadAttempted = false;

    ::GameEngine::Rendering::PipelineDesc m_ResolvePipeline{};
    ::GameEngine::Rendering::GraphicsPipelineId m_ResolvePipelineId{};
    ::GameEngine::Rendering::DescriptorSetLayoutDesc m_ResolveLayout{};
    bool m_ResolveLoadAttempted = false;
};

} // namespace GameEngine::Engine::Renderer
