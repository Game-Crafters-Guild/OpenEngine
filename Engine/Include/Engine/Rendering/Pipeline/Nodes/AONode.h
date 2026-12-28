#pragma once

#include "Engine/Rendering/AmbientOcclusion/GtaoHistory.h"
#include "Engine/Rendering/AmbientOcclusion/GtaoQuality.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Types/FlatMap.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
// Before World: prepare representative depth + filtered depth mips, evaluate
// visibility/bent normals, denoise, optionally reproject, and optionally upsample.
// Publishes rgba8 View.GTAO (encoded world bent normal in rgb, visibility in a).
// JSON: {"type":"AmbientOcclusion", "quality":"medium", "temporal":true,
//        "output":"View.GTAO"}. Quality: low (quarter), medium (half), high/ultra (full).
class AONode final : public IRenderPipelineNode
{
  public:
    const char* GetTypeName() const override { return "AmbientOcclusion"; }
    bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) override;
    void Declare(RenderPipelineInstance& instance, const PipelineDeclareContext& ctx) override;
    void DeclareForView(ViewDeclare& d) override;
    /// True when GTAO runs for `viewId` in `worldId`: the player's limit is not Off, device supports
    /// float32-filterable, view is not letterboxed, and effective AO intensity (authored volume or GI
    /// default) exceeds threshold.
    static bool IsActiveForView(const Engine::Renderer::RenderServices& services,
                                Rendering::ViewId viewId, uint64_t worldId);

    // Contact-scale defaults used when an enabled DDGI volume runs GTAO without an authored
    // AmbientOcclusionEffect volume (0.60 m radius, 0.15 m thickness keeps thin geometry from
    // over-occluding open ground behind it while keeping floor-wall and object contact pools).
    static constexpr float kGiDefaultAOIntensity = 1.0f;
    static constexpr float kGiDefaultAORadius = 0.60f;
    static constexpr float kGiDefaultAOThickness = 0.15f;

    // Asks for the pipelines of the stages that DeclareForView dispatches, for a view with AO active.
    void RequestPipelinesAhead(const ViewPipelinesAhead& ahead) override;

  private:
    void LoadShaders(Rendering::IDevice* device);

    enum Stage : size_t
    {
        Prepare,
        DepthMip,
        Sweep,
        Blur,
        Upsample,
        Temporal,
        StageCount
    };
    // True when DeclareForView dispatches `stage` at the node's settings and `quality`.
    bool DispatchesStage(size_t stage, const GtaoQualitySettings& quality) const;
    struct Shader
    {
        Rendering::ComputePipelineId Pipeline{};
        std::unique_ptr<Rendering::ShaderMeta> Meta;
        // The set-0 description of each dispatch. The shader load sets its layout; a dispatch uses it without a copy.
        Rendering::DescriptorSetDesc Set0{.debugName = "GTAO.Set0", .transient = true};
    };
    struct HistoryRecord
    {
        uint64_t WrittenFrame = ~uint64_t{0};
        uint32_t Parity = 1;
        GtaoHistoryKey Key{};
        Rendering::CameraData Camera{};
    };
    /// Per-view state that outlives a frame. Pool names are built once so the
    /// declare path does not concatenate strings every frame; Committed is the
    /// history the last temporal dispatch actually wrote, Pending is what this
    /// frame's dispatch will commit if it runs to completion.
    struct ViewState
    {
        std::string DepthMipsPool;
        std::string OutputPool;
        std::array<std::string, 2> HistoryPool;
        std::array<std::string, 2> SurfacePool;
        HistoryRecord Committed;
        HistoryRecord Pending;
        // Any failed setup prevents dependent dispatches from treating unwritten
        // intermediates as valid and, especially, from accepting them as history.
        bool ChainValid = false;
    };

    ViewState& ViewStateFor(uint32_t viewId);

    std::string m_Id;
    std::string m_OutputKey = Names::View::GTAO;
    GtaoQuality m_Quality = GtaoQuality::Medium;
    bool m_Temporal = true;
    bool m_LoadAttempted = false;
    std::array<Shader, StageCount> m_Shaders{};
    FlatMap<uint32_t, ViewState> m_Views;
    Rendering::SamplerHandle m_Sampler{};
};
} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
