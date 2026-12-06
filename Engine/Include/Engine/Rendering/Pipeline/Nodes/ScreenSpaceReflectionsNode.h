#pragma once

#include "Engine/Rendering/Pipeline/Nodes/DepthResolveNode.h"
#include "Engine/Rendering/Pipeline/Nodes/HZBBuildNode.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/Pipeline/ViewContentStamp.h"
#include "Engine/Rendering/Pipeline/ViewMotionVectors.h"
#include "Engine/Rendering/PostProcessSettings.h"

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Rect.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Types/FlatMap.h"

#include <array>
#include <memory>
#include <string>

namespace GameEngine::Rendering
{
struct CameraData;
}

namespace GameEngine::Engine::Renderer
{
struct ViewLetterbox;
}

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
// FidelityFX SSSR-style Forward+ reflections: material classification and a
// compact indirect ray list, stochastic GGX VNDF HiZ intersection, dedicated
// reflection reprojection/prefilter/temporal accumulation, then BRDF-aware HDR
// composite. The history is independent of the engine's TAA implementation.
//
// The chain traces View.DepthResolvedPostOcean, the view depth after its last
// writer, and marches the nearest-surface pyramid (View.SSRHiZ) this node builds
// from that same depth, so the march and the hit test see the same surfaces (the
// water and the phase-B recover among them).
class ScreenSpaceReflectionsNode final : public IRenderPipelineNode
{
  public:
    // Node objects are re-instantiated wholesale on blueprint reload, device
    // rebuild and frame-stream eviction, so the samplers and the uploaded
    // blue-noise tile are released here instead of leaking a set per rebuild.
    ~ScreenSpaceReflectionsNode() override;

    const char* GetTypeName() const override { return "ScreenSpaceReflections"; }

    bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) override;
    void Declare(RenderPipelineInstance& instance, const PipelineDeclareContext& ctx) override;
    void DeclareForView(ViewDeclare& d) override;

    // The camera's viewport inside the render target, in target UV. A
    // letterboxed view rasterizes the world into a sub-rectangle of a
    // full-size target, and the SSR kernels convert between target UV and the
    // camera's NDC on every ray, so they are handed this rather than assuming
    // the viewport fills the target. Degenerate inputs fall back to the whole
    // target, which is what an inactive letterbox means.
    static Mathematics::Rect ComputeViewportRect(const ViewLetterbox& letterbox,
                                                 uint32_t targetWidth, uint32_t targetHeight);

    /// The inverse of the previous unjittered view-projection, moved into the current render origin sector
    /// (RenderOrigin.h): it takes the previous frame's NDC to the frame the kernels rebuild points in.
    static Mathematics::Matrix4x4 PreviousInverseViewProjection(const Rendering::CameraData& current,
                                                                const Rendering::CameraData& previous);

    /// The frame index the view's last declared SSSR passes push as `frameIndex`. It holds while
    /// the view is still (ViewContentStamp::ViewIsStill), so the trace repeats its samples; a
    /// frame that can change the image advances it. 0 for a view the node has not declared.
    uint32_t TraceFrameIndex(Rendering::ViewId view) const;

  private:
    enum Program : size_t
    {
        Classify,
        PrepareArgs,
        Intersect,
        Reproject,
        Prefilter,
        Temporal,
        Composite,
        ProgramCount
    };

    struct ComputeProgram
    {
        Rendering::ComputePipelineId Pipeline{};
        std::unique_ptr<Rendering::ShaderMeta> Meta;
        Rendering::DescriptorSetLayoutDesc Set0Layout{};
    };

    struct ViewHistory
    {
        uint64_t LastWrittenFrame = ~0ull;
        uint64_t HistoryFrame = 0;
        uint32_t Width = 0;
        uint32_t Height = 0;
        ViewContentStamp Content{};
        uint32_t NoiseFrame = 0;
        uint32_t TraceFrame = 0; // NoiseFrame, or GE_SSSR_FRAME_PIN when set
    };

    // Declares the SSSR chain for the view; false when the view renders without it this frame.
    bool DeclareChain(ViewDeclare& d);
    void LoadShaders(Rendering::IDevice* device);
    Rendering::DescriptorSetHandle NewSet(Rendering::IDevice* device, Program program,
                                           const char* debugName) const;
    Rendering::PipelineHandle BeginProgram(Rendering::RenderGraph::RGContext& ctx,
                                            Program program,
                                            Rendering::DescriptorSetHandle set,
                                            const PostProcessSettings& settings,
                                            uint32_t frameIndex,
                                            bool historyValid,
                                            const Mathematics::Rect& viewportRect) const;

    // Non-owning; retained from LoadShaders so the destructor can release the
    // device objects created there.
    Rendering::IDevice* m_Device = nullptr;
    ViewMotionVectors m_MotionVectors;
    // The trace depth when the ocean step published no View.DepthResolvedPostOcean: that copy,
    // taken here after every pass that writes the view depth, and published under the same name.
    DepthResolveNode m_TraceDepthResolve;
    // The nearest-surface (MAX) pyramid of View.DepthResolvedPostOcean, published as View.SSRHiZ.
    HZBBuildNode m_TracePyramid;
    std::string m_Id;
    std::string m_InputKey = "SceneColor";
    std::string m_OutputKey = "HDRSSSR";
    bool m_LoadAttempted = false;
    bool m_ShadersLoaded = false;
    // One-time diagnostic: SSSR active but the world pass published no
    // *.Written G-buffer signal (e.g. MSAA on the view).
    bool m_WarnedGBufferMissing = false;
    bool m_LoggedSkipReason = false;
    bool m_LoggedChainDeclared = false;
    std::array<ComputeProgram, ProgramCount> m_Programs{};
    Rendering::SamplerHandle m_PointSampler{};
    Rendering::SamplerHandle m_LinearSampler{};
    // Precomputed void-and-cluster blue-noise tile (RG8), uploaded once in
    // LoadShaders and sampled by the intersect pass with a per-frame R2 rotation.
    Rendering::TextureHandle m_BlueNoiseTexture{};
    FlatMap<uint32_t, ViewHistory> m_ViewHistory;
};
} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
