#include "SceneView/SceneViewGridRenderer.h"

#include "SceneView/SceneViewGridPushBlock.h"

#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/ReverseZ.h"

#include <vector>

namespace GameEngine {

using namespace Rendering;

// ---------------------------------------------------------------------------
// Shader loading (cached, loaded once per process)
// ---------------------------------------------------------------------------

static bool LoadGridShaderBytes(std::vector<uint8_t>& outVs, std::vector<uint8_t>& outFs)
{
    static std::vector<uint8_t> sVs;
    static std::vector<uint8_t> sFs;
    static bool sTried = false;

    if (!sTried)
    {
        sTried = true;
        sVs = Utils::LoadShaderFile("Shaders/infinite_grid.vert.spv");
        sFs = Utils::LoadShaderFile("Shaders/infinite_grid.frag.spv");
    }

    outVs = sVs;
    outFs = sFs;
    return !outVs.empty() && !outFs.empty();
}

static bool LoadGrid2DShaderBytes(std::vector<uint8_t>& outVs, std::vector<uint8_t>& outFs)
{
    static std::vector<uint8_t> sVs;
    static std::vector<uint8_t> sFs;
    static bool sTried = false;

    if (!sTried)
    {
        sTried = true;
        sVs = Utils::LoadShaderFile("Shaders/infinite_grid.vert.spv");
        sFs = Utils::LoadShaderFile("Shaders/infinite_grid_2d.frag.spv");
    }

    outVs = sVs;
    outFs = sFs;
    return !outVs.empty() && !outFs.empty();
}

// ---------------------------------------------------------------------------
// Pipeline creation (shared by both modes)
// ---------------------------------------------------------------------------

static GraphicsPipelineDesc BuildGridPipelineDesc(const std::vector<uint8_t>& vs,
                                                  const std::vector<uint8_t>& fs,
                                                  const char* debugName)
{
    GraphicsPipelineDesc gd{};
    gd.Kind = GraphicsPipelineKind::VertexFragment;
    gd.VertexShader = std::make_shared<const std::vector<uint8_t>>(vs);
    gd.PixelShader  = std::make_shared<const std::vector<uint8_t>>(fs);
    gd.DebugName = debugName;
    gd.Topology  = PrimitiveTopology::TriangleList;

    DynamicStateInfo dyn{};
    dyn.states.push_back(DynamicState::Viewport);
    dyn.states.push_back(DynamicState::Scissor);
    gd.DynamicState = std::move(dyn);

    gd.Rasterization.cullMode = CullModeFlagBits::None;
    // Depth test ON so the grid is occluded by scene geometry. Depth write
    // OFF so the grid doesn't occlude gizmos drawn after it.
    gd.DepthStencil.depthTestEnable  = true;
    gd.DepthStencil.depthWriteEnable = false;
    gd.DepthStencil.depthCompareOp   = ReverseZ::kNearerOrEqual;

    ColorBlendAttachmentState blend{};
    blend.blendEnable = true;
    blend.srcColorBlendFactor = BlendFactor::One;
    blend.dstColorBlendFactor = BlendFactor::OneMinusSrcAlpha;
    blend.srcAlphaBlendFactor = BlendFactor::One;
    blend.dstAlphaBlendFactor = BlendFactor::OneMinusSrcAlpha;
    gd.ColorBlend.attachments = {blend};

    gd.PushConstants.Size      = sizeof(SceneViewGridPushBlock);
    gd.PushConstants.StageMask = kShaderStageFragment;

    return gd;
}

// ---------------------------------------------------------------------------
// Record
// ---------------------------------------------------------------------------

void SceneViewGridRenderer::RecordRG(const Rendering::RenderGraph::RGContext& ctx,
                                      const Rendering::CameraData* cam,
                                      const Mathematics::WorldPosition& eye,
                                      bool is2DMode,
                                      float camDistance,
                                      float viewportH,
                                      float gridOpacity,
                                      uint32_t gridColor)
{
    if (!cam)
        return;

    auto* cl = ctx.Cmd;
    auto* device = ctx.GetDevice();
    if (!cl || !device)
        return;

    // The format key (incl. sample count) comes from the RenderGraph pass's declared
    // attachments, so no member sample-keyed cache is needed: intern the desc
    // (device-deduped) and resolve through the device's variant cache.
    std::vector<uint8_t> vs, fs;
    const bool loaded = is2DMode ? LoadGrid2DShaderBytes(vs, fs) : LoadGridShaderBytes(vs, fs);
    if (!loaded)
        return;
    const PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(device->InternGraphicsPipeline(
        BuildGridPipelineDesc(vs, fs, is2DMode ? "SV_InfiniteGrid2D" : "SV_InfiniteGrid")));
    if (!pipe.IsValid())
        return;

    cl->SetPipeline(pipe);

    if (!is2DMode)
        cl->SetPushConstants(MakeSceneViewGridPushBlock(*cam, eye, gridOpacity, gridColor));
    else
        cl->SetPushConstants(MakeSceneViewGrid2DPushBlock(*cam, eye, camDistance, viewportH, gridOpacity, gridColor));

    cl->Draw(3u, 1u);
}

} // namespace GameEngine
