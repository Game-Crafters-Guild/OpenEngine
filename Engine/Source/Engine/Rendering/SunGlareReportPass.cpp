#include "SunGlareReportPass.h"

#include "Engine/Rendering/Pipeline/PipelineFrameResources.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Rendering/Core/Device.h"

#include <string>

namespace GameEngine::Engine::Renderer
{

using namespace ::GameEngine::Rendering;
using Pipeline::PipelineBufferBindingRG;
using Pipeline::ViewDeclare;

namespace
{

// What the report pass binds: the glare pass's own push constants and inputs.
struct ReportPassInputs
{
    GraphicsPipelineId Pipeline{};
    const DescriptorSetLayoutDesc* Layout = nullptr;
    SamplerHandle Sampler{};
    std::array<SunGlarePushConstants, SunGlareReportPass::kTexels> Draws{};
    RenderGraph::RGTexture Transmittance{};
    RenderGraph::RGTexture Depth{};
    RenderGraph::RGBuffer Casters{};
    PipelineBufferBindingRG CastersStandIn{};
    uint32_t CastersBufferBytes = 0;
    uint32_t TransmittanceBinding = 0;
    uint32_t DepthBinding = 0;
    uint32_t CastersBinding = 0;
};

// One draw of the glare's vertex stage into each texel, bound as the glare pass binds it.
void RecordReportDraws(RenderGraph::RGContext& ctx, const ReportPassInputs& inputs)
{
    auto* device = ctx.GetDevice();
    auto* commands = ctx.Cmd;
    if (!device || !commands)
        return;
    const PipelineHandle pipeline = ctx.GetOrCreatePipelineVariant(inputs.Pipeline);
    const TextureHandle transmittanceTexture = ctx.GetTexture(inputs.Transmittance);
    if (!pipeline.IsValid() || !transmittanceTexture.IsValid())
        return;
    const TextureHandle depthTexture = inputs.Depth.IsValid() ? ctx.GetTexture(inputs.Depth) : TextureHandle{};
    const BufferHandle castersBuffer = inputs.Casters.IsValid() ? ctx.GetBuffer(inputs.Casters) : BufferHandle{};

    DescriptorSetDesc descriptorSetDesc{};
    descriptorSetDesc.layout = *inputs.Layout;
    descriptorSetDesc.debugName = "SunGlare.Report.DS";
    descriptorSetDesc.transient = true;
    auto descriptorSet = device->CreateDescriptorSet(descriptorSetDesc);
    device->UpdateCombinedImageSamplerBinding(descriptorSet, inputs.TransmittanceBinding, transmittanceTexture,
                                              inputs.Sampler);
    device->UpdateCombinedImageSamplerBinding(descriptorSet, inputs.DepthBinding,
                                              depthTexture.IsValid() ? depthTexture : transmittanceTexture,
                                              inputs.Sampler);
    if (castersBuffer.IsValid())
        device->UpdateStorageBufferBinding(descriptorSet, inputs.CastersBinding, castersBuffer, 0,
                                           inputs.CastersBufferBytes);
    else
        device->UpdateStorageBufferBinding(descriptorSet, inputs.CastersBinding, inputs.CastersStandIn.Buffer,
                                           inputs.CastersStandIn.Offset, inputs.CastersStandIn.Size);

    commands->SetPipeline(pipeline);
    commands->BindDescriptorSet(0, descriptorSet, pipeline);
    for (uint32_t texel = 0; texel < SunGlareReportPass::kTexels; ++texel)
    {
        commands->SetViewport(static_cast<float>(texel), 0.0f, 1.0f, 1.0f);
        commands->SetScissor(texel, 0, 1, 1);
        commands->SetPushConstants(inputs.Draws[texel]);
        commands->Draw(3, 1);
    }
}

} // namespace

std::array<SunGlarePushConstants, SunGlareReportPass::kTexels> SunGlareReportPass::MakeDraws(
    const SunGlarePushConstants& glare)
{
    std::array<SunGlarePushConstants, kTexels> draws{glare, glare, glare};
    // sun_glare_vs.glsl: the scale is params.x times min(probe, casters times horizon.x). With params.x and
    // horizon.x at 1, horizon.w at 0 makes casters 1 and params.w at 0 makes the probe 1; both are in [0, 1].
    draws[1].Params.x = 1.0f;
    draws[1].Horizon.x = 1.0f;
    draws[1].Horizon.w = 0.0f;
    draws[2].Params.x = 1.0f;
    draws[2].Horizon.x = 1.0f;
    draws[2].Params.w = 0.0f;
    return draws;
}

std::shared_ptr<RGReadbackTicket> SunGlareReportPass::Declare(ViewDeclare& d, SunGlareRenderFeature& feature,
                                                              uint32_t depthSamples, const SunGlarePushConstants& pc,
                                                              RenderGraph::RGTexture transmittance,
                                                              RenderGraph::RGTexture depth,
                                                              RenderGraph::RGBuffer casters,
                                                              const PipelineBufferBindingRG& castersStandIn,
                                                              uint32_t castersBufferBytes)
{
    ReportPassInputs inputs{};
    inputs.Pipeline = feature.GetReportPipelineId(depthSamples);
    if (!inputs.Pipeline.IsValid())
        return nullptr;
    // The feature outlives the frame, so the pass reads its layout in place.
    inputs.Layout = &feature.GetReportLayout(depthSamples);
    inputs.Sampler = feature.GetSampler();
    inputs.Draws = MakeDraws(pc);
    inputs.Transmittance = transmittance;
    inputs.Depth = depth;
    inputs.Casters = casters;
    inputs.CastersStandIn = castersStandIn;
    inputs.CastersBufferBytes = castersBufferBytes;
    inputs.TransmittanceBinding = feature.GetTransmittanceBinding();
    inputs.DepthBinding = feature.GetDepthBinding();
    inputs.CastersBinding = feature.GetCastersBinding();

    TextureDesc desc{};
    desc.width = kTexels;
    desc.height = 1;
    desc.depth = desc.mipLevels = desc.arrayLayers = desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
    desc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::TransferSrc);
    const std::string& passName = d.PassName("Report");
    const RenderGraph::RGTexture texels = d.Frame.CreateTexture(passName.c_str(), desc);
    if (!texels.IsValid())
        return nullptr;

    d.Frame.AddPass(
        passName.c_str(), Rendering::PassPhase::kPostProcess,
        [&](RenderGraph::RGPassBuilder& p)
        {
            // DecodeSunGlareVertexTerms reads a texel that holds the clear value as "not drawn".
            RenderGraph::RGAttachmentOps ops{};
            ops.Load = RenderGraph::RGLoadOp::Clear;
            ops.Store = RenderGraph::RGStoreOp::Store;
            ops.Clear.Color = ColorLinear(-1.0f, -1.0f, -1.0f, -1.0f);
            p.AttachColor(0, texels, ops);
            p.Read(transmittance, RenderGraph::RGTextureRead::SampledVertex);
            if (depth.IsValid())
                p.Read(depth, RenderGraph::RGTextureRead::SampledVertex);
            if (casters.IsValid())
                p.Read(casters, RenderGraph::RGBufferRead::Storage);
            else if (castersStandIn.Graph.IsValid())
                p.Read(castersStandIn.Graph, RenderGraph::RGBufferRead::Storage);
        },
        [inputs](RenderGraph::RGContext& ctx) { RecordReportDraws(ctx, inputs); });
    return RequestTextureReadbackRG(d.Services.GetDevice(), d.Frame, texels, passName.c_str());
}

} // namespace GameEngine::Engine::Renderer
