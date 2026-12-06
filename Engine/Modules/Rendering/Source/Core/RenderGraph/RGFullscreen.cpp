#include "Rendering/Core/RenderGraph/RGFullscreen.h"

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/Shader/ShaderLayoutShape.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include "Logger/Logger.h"

#include <array>
#include <cassert>
#include <span>

namespace GameEngine::Rendering::RenderGraph
{

PipelineDesc MakeFullscreenPipelineDesc(const char* debugName)
{
    PipelineDesc pd{};
    pd.type = PipelineType::Graphics;
    pd.rasterizationSamples = 1;
    pd.EnableDepthTest(false);
    pd.SetCullingMode(CullModeFlagBits::None);
    pd.AddDynamicState(DynamicState::Viewport);
    pd.AddDynamicState(DynamicState::Scissor);
    pd.debugName = debugName;
    return pd;
}

RGPass AddFullscreenPass(RGFrame& frame, const RGFullscreenDesc& desc)
{
    assert(desc.Name && desc.Target.IsValid() && "AddFullscreenPass: name + target required");
    // Over a cap the pass is refused whole: dropping the inputs past the cap would bind a shader
    // whose descriptors are partly unwritten.
    if (desc.Textures.size() > kMaxFullscreenTextureInputs || desc.Buffers.size() > kMaxFullscreenBufferInputs)
    {
        Logger::Log::Error("AddFullscreenPass '{}': {} texture and {} buffer inputs exceed the caps of {} and "
                           "{} (RGFullscreen.h); the pass is not declared",
                           desc.Name, desc.Textures.size(), desc.Buffers.size(), kMaxFullscreenTextureInputs,
                           kMaxFullscreenBufferInputs);
        return {};
    }
    if (desc.Layout == nullptr)
    {
        Logger::Log::Error("AddFullscreenPass '{}': no set 0 layout; set RGFullscreenDesc::Layout to the set 0 "
                           "layout of the pipeline. The pass is not declared",
                           desc.Name);
        return {};
    }

    // The spans die with the caller's frame; the exec lambda carries copies.
    std::array<RGFullscreenTextureInput, kMaxFullscreenTextureInputs> textures{};
    const uint32_t textureCount = static_cast<uint32_t>(desc.Textures.size());
    for (uint32_t i = 0; i < textureCount; ++i)
        textures[i] = desc.Textures[i];
    std::array<RGFullscreenBufferInput, kMaxFullscreenBufferInputs> buffers{};
    const uint32_t bufferCount = static_cast<uint32_t>(desc.Buffers.size());
    for (uint32_t i = 0; i < bufferCount; ++i)
        buffers[i] = desc.Buffers[i];

    const RGResourceDesc& target = frame.Graph().ResourceDesc(desc.Target.Id);
    if (desc.SecondTarget.IsValid())
    {
        const RGResourceDesc& second = frame.Graph().ResourceDesc(desc.SecondTarget.Id);
        if (second.Width != target.Width || second.Height != target.Height || second.SampleCount != target.SampleCount)
        {
            Logger::Log::Error("AddFullscreenPass '{}': the second target is {}x{} x{} and the target is {}x{} x{}; "
                               "give both the same size and sample count. The pass is not declared",
                               desc.Name, second.Width, second.Height, second.SampleCount, target.Width,
                               target.Height, target.SampleCount);
            return {};
        }
    }
    uint32_t width = desc.Width;
    uint32_t height = desc.Height;
    if (width == 0 || height == 0)
    {
        width = target.Width;
        height = target.Height;
    }
    // A viewport smaller than the target leaves pixels unwritten.
    RGAttachmentOps ops = desc.Ops;
    if (ops.WritesEveryPixel && (width != target.Width || height != target.Height))
    {
        assert(false && "AddFullscreenPass: WritesEveryPixel needs a viewport that covers the target");
        ops.WritesEveryPixel = false;
    }

    return frame.AddPass(
        desc.Name, desc.Phase,
        [&](RGPassBuilder& p)
        {
            for (uint32_t i = 0; i < textureCount; ++i)
            {
                if (textures[i].Texture.IsValid())
                    p.Read(textures[i].Texture, RGTextureRead::Sampled);
            }
            for (uint32_t i = 0; i < bufferCount; ++i)
            {
                if (buffers[i].Declare.IsValid())
                    p.Read(buffers[i].Declare,
                           buffers[i].IsStorage ? RGBufferRead::Storage : RGBufferRead::Uniform);
            }
            p.AttachColor(0, desc.Target, ops);
            if (desc.SecondTarget.IsValid())
                p.AttachColor(1, desc.SecondTarget, ops);
        },
        [textures, textureCount, buffers, bufferCount, pipeline = desc.Pipeline,
         layout = desc.Layout, width, height](RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            auto* cl = ctx.Cmd;
            if (!dev || !cl)
                return;
            const auto pso = ctx.GetOrCreatePipelineVariant(pipeline);
            if (!pso.IsValid())
                return;

            // Resolve every texture input BEFORE creating the descriptor set: a
            // required input whose physical is missing skips the draw entirely
            // (the graph's cull already dropped truly-dead reads; this covers
            // declined imports), and a binding that would end up unwritten also
            // skips rather than feeding the driver an invalid descriptor.
            std::array<TextureHandle, kMaxFullscreenTextureInputs> resolved{};
            std::array<SamplerHandle, kMaxFullscreenTextureInputs> samplers{};
            for (uint32_t i = 0; i < textureCount; ++i)
            {
                const RGFullscreenTextureInput& in = textures[i];
                TextureHandle physical{};
                if (in.Texture.IsValid())
                {
                    physical = ctx.GetTexture(in.Texture);
                    if (!physical.IsValid() && in.Required)
                        return;
                }
                if (!physical.IsValid())
                    physical = in.RawTexture;
                SamplerHandle sampler = in.Sampler;
                if (!physical.IsValid())
                {
                    physical = in.Fallback;
                    if (in.FallbackSampler.IsValid())
                        sampler = in.FallbackSampler;
                }
                if (!physical.IsValid() || !sampler.IsValid())
                    return;
                resolved[i] = physical;
                samplers[i] = sampler;
            }
            for (uint32_t i = 0; i < bufferCount; ++i)
            {
                if (!buffers[i].Buffer.IsValid())
                    return; // e.g. an upload-ring allocation that failed at declare
            }

            std::array<DescriptorWrite, kMaxFullscreenTextureInputs + kMaxFullscreenBufferInputs> writes{};
            uint32_t writeCount = 0;
            for (uint32_t i = 0; i < textureCount; ++i)
            {
                DescriptorWrite& w = writes[writeCount++];
                w.Binding = textures[i].Binding;
                w.Type = DescriptorType::CombinedImageSampler;
                w.Texture = resolved[i];
                w.Sampler = samplers[i];
            }
            for (uint32_t i = 0; i < bufferCount; ++i)
            {
                const RGFullscreenBufferInput& b = buffers[i];
                DescriptorWrite& w = writes[writeCount++];
                w.Binding = b.Binding;
                w.Type = b.IsStorage ? DescriptorType::StorageBuffer : DescriptorType::UniformBuffer;
                w.Buffer = b.Buffer;
                w.Offset = b.Offset;
                w.Range = b.Size;
            }
            const DescriptorSetHandle ds = dev->GetOrCreateDescriptorSet(
                *layout, std::span<const DescriptorWrite>(writes.data(), writeCount), "RGFullscreen.DS");
            if (!ds.IsValid())
                return;

            cl->SetPipeline(pso);
            cl->SetViewport(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height));
            cl->SetScissor(0, 0, width, height);
            cl->BindDescriptorSet(0, ds, pso);
            cl->Draw(3, 1);
        });
}

RGPass AddCopyPass(RGFrame& frame, RGTexture source, RGTexture dest, const char* name,
                   int32_t phase, GraphicsPipelineId pipeline, GraphicsPipelineId msaaPipeline,
                   const DescriptorSetLayoutDesc* layout, const DescriptorSetLayoutDesc* msaaLayout,
                   SamplerHandle sampler, uint32_t width, uint32_t height)
{
    const RGResourceDesc& sd = frame.Graph().ResourceDesc(source.Id);
    const bool msaa = sd.SampleCount > 1;

    RGFullscreenTextureInput input{};
    input.Binding = 0;
    input.Texture = source;
    input.Sampler = sampler;
    input.Required = true;

    RGFullscreenDesc desc{};
    desc.Name = name;
    desc.Phase = phase;
    desc.Pipeline = msaa ? msaaPipeline : pipeline;
    desc.Layout = msaa ? msaaLayout : layout;
    desc.Textures = std::span<const RGFullscreenTextureInput>(&input, 1);
    desc.Target = dest;
    desc.Ops.Load = RGLoadOp::DontCare;
    desc.Ops.Store = RGStoreOp::Store;
    desc.Width = width;
    desc.Height = height;
    return AddFullscreenPass(frame, desc);
}

bool LoadFullscreenPipelineDesc(const char* package, ShaderSourceKind kind, const char* pipelineName,
                                const char* layoutName, std::span<const DescriptorBinding> bindings,
                                DescriptorSetLayoutDesc& outLayout, PipelineDesc& outPipeline, std::string* outError)
{
    ShaderPackage pkg{};
    if (!LoadShaderPkg(package, kind, pkg, outError))
        return false;
    const auto vs = pkg.stageBytes.find("vs");
    const auto fs = pkg.stageBytes.find("fs");
    if (vs == pkg.stageBytes.end() || fs == pkg.stageBytes.end() || vs->second.empty() ||
        fs->second.empty())
    {
        if (outError)
            *outError = std::string(package) + " has no vertex (vs) or fragment (fs) stage; a fullscreen pass needs both";
        return false;
    }

    outLayout = {};
    outLayout.debugName = layoutName;
    outLayout.bindings.assign(bindings.begin(), bindings.end());
    ApplyMetaImageShapeToLayout(pkg.meta, outLayout);

    outPipeline = MakeFullscreenPipelineDesc(pipelineName);
    outPipeline.vertexShader = vs->second;
    outPipeline.pixelShader = fs->second;
    outPipeline.descriptorSetLayouts.push_back(outLayout);
    return true;
}

bool LoadCopyPipelineDesc(ShaderSourceKind kind, const char* pipelineName, const char* layoutName,
                          DescriptorSetLayoutDesc& outLayout, PipelineDesc& outPipeline)
{
    const DescriptorBinding source{0, DescriptorType::CombinedImageSampler, 1, kShaderStageFragment};
    return LoadFullscreenPipelineDesc("Shaders/copy.shaderpkg", kind, pipelineName, layoutName, {&source, 1},
                                      outLayout, outPipeline, nullptr);
}

} // namespace GameEngine::Rendering::RenderGraph
