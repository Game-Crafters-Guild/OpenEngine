#include "Engine/Rendering/Pipeline/TemporalReactiveMask.h"

#include "Engine/Rendering/AntiAliasing.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Rendering/Core/Device.h" // ColorBlendState

namespace GameEngine::Engine::Renderer::Pipeline
{

namespace
{
// The forward output location of the mask (adapter_forward.glsl, oReactive); 0 is the colour.
constexpr uint32_t kReactiveMaskAttachment = 1;

// Whether TemporalAANode resolves this view this frame as far as the view alone decides: TAA mode on a view
// that is not letterboxed.
bool ViewResolvesWithTaa(ViewDeclare& d)
{
    const auto* antiAliasing = d.Services.Views().FindViewAntiAliasing(d.View.id);
    return antiAliasing != nullptr && antiAliasing->Mode == AntiAliasingMode::TAA &&
           !d.Services.Views().GetViewLetterbox(d.View.id).active;
}
} // namespace

Rendering::MaterialKeyword ContributeReactiveMaskTarget(ViewDeclare& d, RenderServices::WorldPassTargetsRG& targets)
{
    if (!targets.Color.IsValid() || !ViewResolvesWithTaa(d))
        return Rendering::MaterialKeyword::None;
    const auto& colorDesc = d.Frame.Graph().ResourceDesc(targets.Color.Id);
    if (colorDesc.SampleCount != 1u || colorDesc.Width == 0u || colorDesc.Height == 0u)
        return Rendering::MaterialKeyword::None;

    Rendering::TextureDesc desc{};
    desc.width = colorDesc.Width;
    desc.height = colorDesc.Height;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(Rendering::TextureFormat::R16_FLOAT);
    desc.usage =
        static_cast<uint32_t>(Rendering::TextureUsage::RenderTarget | Rendering::TextureUsage::ShaderResource);
    desc.debugName = "TAA.ReactiveMask";
    const Rendering::RenderGraph::RGTexture mask = d.Frame.CreateTexture(d.PassName("TAA.ReactiveMask").c_str(), desc);
    if (!mask.IsValid())
        return Rendering::MaterialKeyword::None;

    Rendering::RenderGraph::RGAttachmentOps ops{};
    ops.Load = Rendering::RenderGraph::RGLoadOp::Clear;
    ops.Store = Rendering::RenderGraph::RGStoreOp::Store;
    ops.Clear.Color = ColorLinear(0.0f, 0.0f, 0.0f, 0.0f);
    targets.AddExtraColor(kReactiveMaskAttachment, mask, ops);
    d.PublishTexture(Names::View::ReactiveMask, mask);
    return Rendering::MaterialKeyword::ReactiveMask;
}

void ApplyReactiveMaskBlend(Rendering::MaterialKeyword passKeywords, Rendering::ColorBlendState& blend)
{
    if (!Rendering::HasKeyword(passKeywords, Rendering::MaterialKeyword::ReactiveMask))
        return;
    // A variant whose program lacks the mask output has one attachment; nothing to match.
    if (blend.attachments.size() <= kReactiveMaskAttachment)
        return;
    blend.attachments[kReactiveMaskAttachment] = blend.attachments[0];
}

} // namespace GameEngine::Engine::Renderer::Pipeline
