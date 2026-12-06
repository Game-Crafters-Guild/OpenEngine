#include "Engine/Rendering/SceneColorGrab.h"

#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h" // Pipeline::ViewDeclare
#include "Engine/Rendering/RenderServices.h"

#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineDescTranslator.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGFullscreen.h"

#include <array>
#include <utility>

namespace GameEngine::Engine::Renderer
{

using namespace ::GameEngine::Rendering;

namespace
{
constexpr const char* kResolvePackage = "Shaders/scene_grab_resolve.shaderpkg";

// The resolve's binding 2 (scene_grab_resolve.frag): x is 1 when the depth at binding 1 matches the colour.
struct alignas(16) ResolveParams
{
    uint32_t DepthAware = 0;
    uint32_t Padding[3] = {};
};
static_assert(sizeof(ResolveParams) == 16);
} // namespace

SceneColorGrab::SceneColorGrab(std::string debugName) : m_DebugName(std::move(debugName))
{
    m_CopyLayoutName = m_DebugName + ".Copy.Set0";
    m_CopyPipelineName = m_DebugName + ".Copy";
    m_ResolveLayoutName = m_DebugName + ".Resolve.Set0";
    m_ResolvePipelineName = m_DebugName + ".Resolve";
    m_ResolvePassName = m_DebugName + "Resolve";
    m_SamplerName = m_DebugName + "_Sampler";
    m_SettleName = m_DebugName + "Settle";
}

SceneColorGrab::~SceneColorGrab()
{
    if (!m_Device)
        return;
    while (!m_Grabs.Empty())
        ReleaseView(m_Grabs.begin()->first);
    if (m_Sampler.IsValid())
        m_Device->DestroySampler(m_Sampler);
}

void SceneColorGrab::OnDeviceRebuilt()
{
    m_Grabs.Clear();
    m_Sampler = {};
}

const SceneColorGrab::ViewGrab* SceneColorGrab::FindReady(ViewId view, const RenderGraph::RGFrame& frame) const
{
    const ViewGrab* grab = m_Grabs.Find(view);
    return grab && grab->Texture.IsValid() && grab->Ready.IsFor(frame) ? grab : nullptr;
}

TextureHandle SceneColorGrab::GetGrabTexture(ViewId view, const RenderGraph::RGFrame& frame) const
{
    const ViewGrab* grab = FindReady(view, frame);
    return grab ? grab->Texture : TextureHandle{};
}

RenderGraph::RGTexture SceneColorGrab::GetGrabTextureRG(ViewId view, const RenderGraph::RGFrame& frame) const
{
    const ViewGrab* grab = FindReady(view, frame);
    return grab ? grab->Graph : RenderGraph::RGTexture{};
}

bool SceneColorGrab::IsDepthMatched(ViewId view, const RenderGraph::RGFrame& frame) const
{
    const ViewGrab* grab = FindReady(view, frame);
    return grab && grab->DepthMatched;
}

bool SceneColorGrab::EnsureCopyPipeline(IDevice& device)
{
    if (!m_CopyLoadAttempted)
    {
        m_CopyLoadAttempted = true; // one attempt: a missing package declines the grab
        if (!RenderGraph::LoadCopyPipelineDesc(device.PreferredShaderSource(), m_CopyPipelineName.c_str(),
                                               m_CopyLayoutName.c_str(), m_CopyLayout, m_CopyPipeline))
            Logger::Log::Warning("SceneColorGrab({}): copy.shaderpkg did not load; the grab declines and its "
                                 "consumers do not refract. Build the CompileShaderPkgs target to stage it.",
                                 m_DebugName);
    }
    if (!m_CopyPipelineId.IsValid() && !m_CopyPipeline.vertexShader.empty())
        m_CopyPipelineId = PipelineDescTranslator::InternGraphics(device, m_CopyPipeline);
    return m_CopyPipelineId.IsValid();
}

bool SceneColorGrab::EnsureResolvePipeline(IDevice& device)
{
    if (!m_ResolveLoadAttempted)
    {
        m_ResolveLoadAttempted = true; // one attempt: a missing package declines the multisampled grab
        // Binding 0 the multisampled colour, 1 the multisampled depth, 2 the options block.
        const std::array<DescriptorBinding, 3> bindings{{{0, DescriptorType::CombinedImageSampler, 1, kShaderStageFragment},
                                                         {1, DescriptorType::CombinedImageSampler, 1, kShaderStageFragment},
                                                         {2, DescriptorType::UniformBuffer, 1, kShaderStageFragment}}};
        std::string error;
        if (!RenderGraph::LoadFullscreenPipelineDesc(kResolvePackage, device.PreferredShaderSource(),
                                                     m_ResolvePipelineName.c_str(), m_ResolveLayoutName.c_str(),
                                                     bindings, m_ResolveLayout, m_ResolvePipeline, &error))
            Logger::Log::Warning("SceneColorGrab({}): {} did not load ({}); a multisampled source is not grabbed and "
                                 "its consumers do not refract. Build the CompileShaderPkgs target to stage it.",
                                 m_DebugName, kResolvePackage, error);
    }
    if (!m_ResolvePipelineId.IsValid() && !m_ResolvePipeline.vertexShader.empty())
        m_ResolvePipelineId = PipelineDescTranslator::InternGraphics(device, m_ResolvePipeline);
    return m_ResolvePipelineId.IsValid();
}

bool SceneColorGrab::EnsureTexture(IDevice& device, ViewGrab& grab, uint32_t width, uint32_t height, uint32_t format)
{
    if (width == 0 || height == 0)
        return false;
    if (!m_Sampler.IsValid())
        m_Sampler = device.CreateSampler(SamplerDesc::MaterialLinearClamp(m_SamplerName.c_str()));
    if (!m_Sampler.IsValid())
        return false;
    if (grab.Texture.IsValid() && width == grab.Width && height == grab.Height && format == grab.Format)
        return true;

    if (grab.Texture.IsValid())
        device.DestroyTexture(grab.Texture);
    grab.Texture = {};

    TextureDesc td{};
    td.width = width;
    td.height = height;
    td.depth = 1;
    td.mipLevels = 1;
    td.arrayLayers = 1;
    td.sampleCount = 1;
    td.format = format;
    td.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
    // The grab rests in ShaderResource: the consumer's descriptor-direct sample sees a stable layout, and the
    // next frame's import starts from a known state.
    td.initialState = ResourceState::ShaderResource;
    td.debugName = grab.Name.c_str();
    grab.Texture = device.CreateTexture(td);
    if (!grab.Texture.IsValid())
        return false;
    grab.Width = width;
    grab.Height = height;
    grab.Format = format;
    return true;
}

bool SceneColorGrab::DeclareResolve(Pipeline::ViewDeclare& d, RenderGraph::RGTexture source,
                                    RenderGraph::RGTexture target)
{
    // The depth resolve keeps sample zero of each pixel. The resolve keeps only the colour samples at that depth,
    // so a refraction that tests against the resolved depth does not show a partly covered edge as a halo.
    const RenderGraph::RGResourceDesc& sourceDesc = d.Frame.Graph().ResourceDesc(source.Id);
    const RenderGraph::RGTexture depth = d.ResolveTexture(Pipeline::Names::View::Depth);
    bool depthMatched = false;
    if (depth.IsValid())
    {
        const RenderGraph::RGResourceDesc& depthDesc = d.Frame.Graph().ResourceDesc(depth.Id);
        depthMatched = depthDesc.SampleCount == sourceDesc.SampleCount && depthDesc.Width == sourceDesc.Width &&
                       depthDesc.Height == sourceDesc.Height;
    }
    const auto params = d.Frame.AllocUpload<ResolveParams>();
    if (!params.Ptr)
        return false;
    *params.Ptr = ResolveParams{depthMatched ? 1u : 0u};

    std::array<RenderGraph::RGFullscreenTextureInput, 2> inputs{};
    inputs[0].Binding = 0;
    inputs[0].Texture = source;
    inputs[0].Sampler = m_Sampler;
    inputs[0].Required = true;
    // Without a matching depth the shader ignores binding 1; the source keeps it a valid multisampled image.
    inputs[1].Binding = 1;
    inputs[1].Texture = depthMatched ? depth : source;
    inputs[1].Sampler = m_Sampler;
    inputs[1].Required = true;
    RenderGraph::RGFullscreenBufferInput uniform{};
    uniform.Binding = 2;
    uniform.Buffer = params.Buffer;
    uniform.Offset = params.Offset;
    uniform.Size = sizeof(ResolveParams);

    RenderGraph::RGFullscreenDesc pass{};
    pass.Name = m_ResolvePassName.c_str();
    pass.Phase = Rendering::PassPhase::kWorldRender;
    pass.Pipeline = m_ResolvePipelineId;
    pass.Layout = &m_ResolveLayout;
    pass.Textures = inputs;
    pass.Buffers = {&uniform, 1};
    pass.Target = target;
    pass.Ops.Load = RenderGraph::RGLoadOp::DontCare;
    pass.Ops.Store = RenderGraph::RGStoreOp::Store;
    pass.Width = d.RenderWidth;
    pass.Height = d.RenderHeight;
    RenderGraph::AddFullscreenPass(d.Frame, pass);
    return depthMatched;
}

RenderGraph::RGTexture SceneColorGrab::DeclareForView(Pipeline::ViewDeclare& d, RenderGraph::RGTexture source)
{
    auto* device = d.Services.GetDevice();
    if (!device || !source.IsValid())
        return {};
    m_Device = device;
    if (!m_ViewReleased)
        m_ViewReleased = d.Services.Views().RegisterViewReleased([this](ViewId view) { ReleaseView(view); });

    // The reference is used only inside this declare: no other view inserts before it returns.
    ViewGrab& grab = m_Grabs.GetOrInsert(d.View.id);
    grab.Ready = {};
    grab.Graph = {};
    grab.DepthMatched = false;
    if (grab.Name.empty())
        grab.Name = m_DebugName + ".View" + std::to_string(d.View.id);

    const RenderGraph::RGResourceDesc sourceDesc = d.Frame.Graph().ResourceDesc(source.Id);
    const bool multisampled = sourceDesc.SampleCount > 1;
    if (!EnsureTexture(*device, grab, d.RenderWidth, d.RenderHeight, sourceDesc.Format))
        return {};
    if (!(multisampled ? EnsureResolvePipeline(*device) : EnsureCopyPipeline(*device)))
        return {};

    // An external import: the graph places the barriers of the copy, the settle and the consumer, and never
    // aliases the texture with a transient.
    const RenderGraph::RGTexture target = d.Frame.ImportExternalTexture(
        grab.Name.c_str(), grab.Texture, ResourceState::ShaderResource, static_cast<TextureFormat>(grab.Format));
    d.MarkPreExposed(target); // a copy of scene colour, stored at the frame's pre-exposure

    if (multisampled)
        grab.DepthMatched = DeclareResolve(d, source, target);
    else
        RenderGraph::AddCopyPass(d.Frame, source, target, m_DebugName.c_str(), Rendering::PassPhase::kWorldRender,
                                 m_CopyPipelineId, GraphicsPipelineId{}, &m_CopyLayout, nullptr,
                                 m_Sampler, d.RenderWidth, d.RenderHeight);

    // Settle: a sampled read with no writer returns the grab to ShaderResource when no consumer reads it, so the
    // next frame's import claim holds. PreventCulling keeps the copy alive in that frame.
    d.Frame.AddPass(
        m_SettleName.c_str(), Rendering::PassPhase::kWorldRender,
        [&](RenderGraph::RGPassBuilder& p)
        {
            p.Read(target, RenderGraph::RGTextureRead::Sampled);
            p.PreventCulling();
        },
        [](RenderGraph::RGContext&) {});

    grab.Ready.Stamp(d.Frame);
    grab.Graph = target;
    return target;
}

void SceneColorGrab::RequestPipeline(IDevice& device, const PipelineFormatKey& source)
{
    // The grab is one single-sample target in the format of the colour it grabs (EnsureTexture).
    const bool multisampled = source.RasterizationSamples > 1;
    if (source.ColorCount == 0 || !(multisampled ? EnsureResolvePipeline(device) : EnsureCopyPipeline(device)))
        return;
    const RenderGraph::RGAttachmentKeyInput target{0u, false, source.ColorFormats[0], 1u};
    device.RequestGraphicsPipeline(multisampled ? m_ResolvePipelineId : m_CopyPipelineId,
                                   RenderGraph::DeriveFormatKey(&target, 1u, TextureFormat{}));
}

void SceneColorGrab::ReleaseView(ViewId view)
{
    const ViewGrab* grab = m_Grabs.Find(view);
    if (!grab)
        return;
    if (m_Device && grab->Texture.IsValid())
        m_Device->DestroyTexture(grab->Texture);
    m_Grabs.Erase(view);
}

} // namespace GameEngine::Engine::Renderer
