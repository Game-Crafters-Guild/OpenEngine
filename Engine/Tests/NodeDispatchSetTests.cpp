// A shader node makes and writes its set 0, and keeps its idle elision record, with no memory request of its own.
// Each memory test counts a steady Execute or Declare of the node against a twin: a test node that does the same work
// and builds nothing, or the same node without idle elision. The set tests count, on a device that counts them, the sets
// that a node makes and the descriptors that it writes. Part of RenderPipelineDeclareTests.
#include "AllocationCountSkip.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "EngineLogCapture.h"
#include "FramePools.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/NamedPushConstantWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "SharedHeadlessDevice.h"
#include "Types/InlineVector.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN
#include "Source/Vulkan/VulkanDevice/VulkanDevice.h"
#endif

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;

namespace
{
constexpr uint64_t kWarmFrames = 3;
constexpr uint64_t kCountedFrames = 3;
constexpr uint32_t kTargetExtent = 64;
constexpr uint32_t kVolumeExtent = 8;

// The debug names the nodes give their sets: the device keeps the name of each set it makes, so a twin names its
// set as its node does.
constexpr const char* kComputeSetName = "Pipeline.ComputeShader.Set0";
constexpr const char* kFullscreenSetName = "Pipeline.FullscreenShader.Set0";
constexpr const char* kGtaoSetName = "GTAO.Set0";

// Blackboard names of the source node's resources, longer than any inline string.
constexpr const char* kSampledColor = "NodeDispatchSet.SampledColorInput";
constexpr const char* kSampledDepth = "NodeDispatchSet.SampledDepthInput";
constexpr const char* kMaskTarget = "NodeDispatchSet.Targets.uMask";
constexpr const char* kVolumeTarget = "NodeDispatchSet.AVolumeTargetWithALongLeafName";
constexpr const char* kStorageBuffer = "NodeDispatchSet.StorageBufferInput";
constexpr const char* kUniformBuffer = "NodeDispatchSet.UniformBufferInput";
constexpr const char* kSecondStorageBuffer = "NodeDispatchSet.SecondStorageBufferInput";
constexpr const char* kThirdStorageBuffer = "NodeDispatchSet.ThirdStorageBufferInput";
// A buffer binding that the shader does not declare, under a name longer than any inline string.
constexpr const char* kLongBindingName = "NodeDispatchSet.AnUnboundBufferBinding";
// A texture input that the shader does not declare, under a name longer than any inline string.
constexpr const char* kLongInputName = "NodeDispatchSet.AnUnboundTextureInput";
constexpr uint64_t kBufferBytes = 4096;

// The upload ring of the test frame: one slot for each frame in flight, each slot in bytes.
constexpr uint32_t kUploadRingSlots = 2;
constexpr uint64_t kUploadRingSlotBytes = 256 * 1024;

// The workgroup edge of the GTAO kernels, in pixels: a dispatch covers its extent in 8x8 groups as the node's does.
constexpr uint32_t kGtaoGroupEdge = 8;

// The push-constant policy that the nodes pass to the shader-meta helpers: the helpers' default.
const MaterialBuilder::PushConstantPolicy kNodePushConstantPolicy{true, 128};

TextureDesc Texture2D(TextureFormat format, TextureUsage usage)
{
    TextureDesc desc{};
    desc.width = kTargetExtent;
    desc.height = kTargetExtent;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(usage);
    return desc;
}

// A texture that a compute pass writes as a storage image and a later pass samples.
TextureDesc StorageTexture(uint32_t width, uint32_t height, TextureFormat format)
{
    TextureDesc desc{};
    desc.width = width;
    desc.height = height;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource);
    return desc;
}

TextureDesc Volume()
{
    TextureDesc desc = StorageTexture(kVolumeExtent, kVolumeExtent, TextureFormat::R16G16B16A16_FLOAT);
    desc.depth = kVolumeExtent;
    return desc;
}

BufferDesc InputBuffer()
{
    BufferDesc desc{};
    desc.size = kBufferBytes;
    desc.usage = static_cast<uint32_t>(BufferUsage::Uniform | BufferUsage::Storage);
    return desc;
}

// The frame's resources that the source node publishes.
struct SourceResources
{
    RenderGraph::RGTexture Color;
    RenderGraph::RGTexture Depth;
    RenderGraph::RGTexture Mask;
    RenderGraph::RGTexture Volume;
    RenderGraph::RGBuffer Buffer;
    RenderGraph::RGBuffer SecondBuffer;
    RenderGraph::RGBuffer ThirdBuffer;
};

// Publishes the frame's test resources under the names the nodes and their twins read. Each buffer binding covers
// the whole buffer, so a write carries an offset and a range.
struct DispatchSourceNode final : IRenderPipelineNode
{
    static SourceResources s_Resources;

    const char* GetTypeName() const override { return "DispatchSource"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override
    {
        d.PublishTexture(kSampledColor, s_Resources.Color);
        d.PublishTexture(kSampledDepth, s_Resources.Depth);
        d.PublishTexture(kMaskTarget, s_Resources.Mask);
        d.PublishTexture(kVolumeTarget, s_Resources.Volume);
        const PipelineBufferBindingRG buffer{d.Frame.PhysicalBuffer(s_Resources.Buffer), 0, kBufferBytes,
                                             s_Resources.Buffer};
        d.PublishBuffer(kStorageBuffer, buffer);
        d.PublishBuffer(kUniformBuffer, buffer);
        d.PublishBuffer(kSecondStorageBuffer,
                        PipelineBufferBindingRG{d.Frame.PhysicalBuffer(s_Resources.SecondBuffer), 0, kBufferBytes,
                                                s_Resources.SecondBuffer});
        d.PublishBuffer(kThirdStorageBuffer,
                        PipelineBufferBindingRG{d.Frame.PhysicalBuffer(s_Resources.ThirdBuffer), 0, kBufferBytes,
                                                s_Resources.ThirdBuffer});
    }
};
SourceResources DispatchSourceNode::s_Resources{};

// The set-0 binding that `name` has in `meta`.
std::optional<uint32_t> Set0Binding(const ShaderMeta& meta, std::string_view name)
{
    for (const DescriptorSetMeta& set : meta.Sets)
    {
        if (set.Set != 0)
            continue;
        for (const DescriptorBindingMeta& binding : set.Bindings)
        {
            if (binding.Name == name)
                return binding.Binding;
        }
    }
    return std::nullopt;
}

// The type that `layout` gives `binding`; the nodes write with it.
DescriptorType LayoutType(const DescriptorSetLayoutDesc& layout, uint32_t binding)
{
    for (const DescriptorBinding& entry : layout.bindings)
    {
        if (entry.binding == binding)
            return entry.type;
    }
    return DescriptorType::UniformBuffer;
}

// One package's pipeline and the kept description of its set 0, built as the nodes build theirs.
struct TwinShader
{
    ShaderMeta Meta;
    ComputePipelineId Compute{};
    GraphicsPipelineId Graphics{};
    DescriptorSetDesc Set0{};
};

// The layout callback of the shader-meta helpers: keeps the set-0 layout, as the nodes do.
void KeepSet0Layout(TwinShader& shader, uint32_t set, const DescriptorSetLayoutDesc& layout)
{
    if (set == 0)
        shader.Set0.layout = layout;
}

bool LoadComputeShader(IDevice& device, const char* package, const char* setName, TwinShader& shader)
{
    ShaderPackage pkg{};
    if (!LoadShaderPkg(package, device.PreferredShaderSource(), pkg))
        return false;
    const auto cs = pkg.stageBytes.find("cs");
    if (cs == pkg.stageBytes.end() || cs->second.empty())
        return false;
    shader.Meta = std::move(pkg.meta);
    shader.Set0.debugName = setName;
    shader.Set0.transient = true;
    ComputePipelineDesc desc{};
    desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(cs->second));
    desc.DebugName = package;
    if (!MaterialHelper::ApplyShaderMetaToComputeDesc(
            device, shader.Meta, desc, MaterialBuilder::MergeMode::Auto, kNodePushConstantPolicy,
            [&shader](uint32_t set, DescriptorSetLayoutDesc& layout) { KeepSet0Layout(shader, set, layout); }))
        return false;
    shader.Compute = device.InternComputePipeline(desc);
    return shader.Compute.IsValid();
}

bool LoadFullscreenShader(IDevice& device, const char* package, TwinShader& shader)
{
    ShaderPackage pkg{};
    if (!LoadShaderPkg(package, device.PreferredShaderSource(), pkg))
        return false;
    const auto vs = pkg.stageBytes.find("vs");
    const auto fs = pkg.stageBytes.find("fs");
    if (vs == pkg.stageBytes.end() || fs == pkg.stageBytes.end())
        return false;
    shader.Meta = std::move(pkg.meta);
    shader.Set0.debugName = kFullscreenSetName;
    shader.Set0.transient = true;
    GraphicsPipelineDesc desc{};
    desc.Kind = GraphicsPipelineKind::VertexFragment;
    desc.VertexShader = std::make_shared<const std::vector<uint8_t>>(std::move(vs->second));
    desc.PixelShader = std::make_shared<const std::vector<uint8_t>>(std::move(fs->second));
    desc.DebugName = package;
    desc.Rasterization.cullMode = CullModeFlagBits::None;
    desc.DepthStencil.depthTestEnable = false;
    desc.DepthStencil.depthWriteEnable = false;
    DynamicStateInfo dynamicState{};
    dynamicState.states = {DynamicState::Viewport, DynamicState::Scissor};
    desc.DynamicState = dynamicState;
    if (!MaterialHelper::ApplyShaderMetaToGraphicsDesc(
            device, shader.Meta, desc, MaterialBuilder::MergeMode::Auto, kNodePushConstantPolicy,
            [&shader](uint32_t set, DescriptorSetLayoutDesc& layout) { KeepSet0Layout(shader, set, layout); }))
        return false;
    shader.Graphics = device.InternGraphicsPipeline(desc);
    return shader.Graphics.IsValid();
}

// Pushes the shader's push-constant block, when it declares one, as zeros: the nodes push it before every draw and
// dispatch, and a twin has no values for it.
void PushTheBlockAsZeros(const ShaderMeta& meta, CommandList* cl)
{
    if (meta.PushConstants.empty())
        return;
    const NamedPushConstantWriter writer(meta, meta.PushConstants[0].Name);
    writer.Flush(cl);
}

using TwinWrites = InlineVector<DescriptorWrite, 8>;

// The ComputeShader node's dispatch: every binding of the recipe in a set that the device keeps, then one group.
class ComputeDispatchTwin final : public IRenderPipelineNode
{
  public:
    enum class Role
    {
        SampledInput,
        BufferInput,
        Target,
        ReadWriteTarget,
        // A buffer the pass reads that the shader does not bind: declared, not written.
        UnboundBufferInput,
        // A texture the pass samples that the shader does not bind: declared, not written.
        UnboundTextureInput
    };
    struct Binding
    {
        const char* Name = nullptr;
        const char* Ref = nullptr;
        Role Use = Role::SampledInput;
    };
    // The bindings in the order the node writes them: buffers, then inputs, then the target.
    struct Recipe
    {
        const char* Package = nullptr;
        std::vector<Binding> Bindings;
    };
    static Recipe s_Recipe;

    const char* GetTypeName() const override { return "ComputeDispatchTwin"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override
    {
        IDevice& device = *d.Services.GetDevice();
        if (!m_Shader.Compute.IsValid() && !LoadComputeShader(device, s_Recipe.Package, kComputeSetName, m_Shader))
            return;
        if (!m_Sampler.IsValid())
            m_Sampler = device.CreateSampler(SamplerDesc::MaterialLinearClamp("ComputeDispatchTwin.LinearClamp"));
        Accesses accesses;
        TwinWrites writes;
        for (const Binding& entry : s_Recipe.Bindings)
        {
            if (entry.Use == Role::UnboundBufferInput)
            {
                accesses.BufferReads.PushBack(d.ResolveBuffer(entry.Ref).Graph);
                continue;
            }
            if (entry.Use == Role::UnboundTextureInput)
            {
                accesses.Reads.PushBack(d.ResolveTexture(entry.Ref));
                continue;
            }
            const std::optional<uint32_t> binding = Set0Binding(m_Shader.Meta, entry.Name);
            if (!binding)
            {
                ADD_FAILURE() << s_Recipe.Package << " has no set-0 binding " << entry.Name;
                return;
            }
            DescriptorWrite write{};
            write.Binding = *binding;
            write.Type = LayoutType(m_Shader.Set0.layout, *binding);
            if (entry.Use == Role::BufferInput)
            {
                const PipelineBufferBindingRG buffer = d.ResolveBuffer(entry.Ref);
                accesses.BufferReads.PushBack(buffer.Graph);
                write.Buffer = buffer.Buffer;
                write.Offset = buffer.Offset;
                write.Range = buffer.Size;
            }
            else
            {
                const RenderGraph::RGTexture texture = d.ResolveTexture(entry.Ref);
                if (entry.Use == Role::SampledInput)
                    accesses.Reads.PushBack(texture);
                else
                    accesses.Targets.PushBack(texture);
                accesses.TargetIsRead = accesses.TargetIsRead || entry.Use == Role::ReadWriteTarget;
                write.Texture = d.Frame.PhysicalTexture(texture);
                if (write.Type == DescriptorType::CombinedImageSampler)
                    write.Sampler = m_Sampler;
            }
            writes.PushBack(write);
        }
        d.Frame.AddComputePass(
            d.PassName().c_str(), PassPhase::kDefault,
            [&accesses](RenderGraph::RGPassBuilder& p) { DeclareAccesses(p, accesses); },
            [this, writes](RenderGraph::RGContext& ctx) { Record(ctx, writes); });
    }

  private:
    struct Accesses
    {
        InlineVector<RenderGraph::RGTexture, 4> Reads;
        InlineVector<RenderGraph::RGBuffer, 4> BufferReads;
        InlineVector<RenderGraph::RGTexture, 1> Targets;
        bool TargetIsRead = false;
    };

    // The node's order: the sampled inputs, the buffers, then the target, read first when the dispatch loads it.
    static void DeclareAccesses(RenderGraph::RGPassBuilder& p, const Accesses& accesses)
    {
        for (const RenderGraph::RGTexture texture : accesses.Reads)
            p.Read(texture, RenderGraph::RGTextureRead::Sampled);
        for (const RenderGraph::RGBuffer buffer : accesses.BufferReads)
            p.Read(buffer, RenderGraph::RGBufferRead::Storage);
        for (const RenderGraph::RGTexture target : accesses.Targets)
        {
            if (accesses.TargetIsRead)
                p.Read(target, RenderGraph::RGTextureRead::Storage);
            p.Write(target, RenderGraph::RGTextureWrite::Storage);
        }
    }

    void Record(RenderGraph::RGContext& ctx, const TwinWrites& writes) const
    {
        IDevice* device = ctx.GetDevice();
        CommandList* cl = ctx.Cmd;
        const PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_Shader.Compute);
        cl->SetPipeline(pipe);
        const DescriptorSetHandle set =
            device->GetOrCreateDescriptorSet(m_Shader.Set0.layout, writes, m_Shader.Set0.debugName);
        cl->BindDescriptorSet(0, set, pipe);
        cl->Dispatch(1, 1, 1);
    }

    TwinShader m_Shader;
    SamplerHandle m_Sampler{};
};
ComputeDispatchTwin::Recipe ComputeDispatchTwin::s_Recipe{};

// The FullscreenShader node's draw: the inputs sampled with a linear clamp sampler and the buffers, in a set that the
// device keeps, one draw into the output.
class FullscreenDrawTwin final : public IRenderPipelineNode
{
  public:
    struct Recipe
    {
        const char* Package = nullptr;
        std::vector<std::pair<const char*, const char*>> Inputs;  // binding, blackboard ref
        std::vector<std::pair<const char*, const char*>> Buffers; // binding, blackboard ref
        const char* Output = nullptr;
    };
    static Recipe s_Recipe;

    const char* GetTypeName() const override { return "FullscreenDrawTwin"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override
    {
        IDevice& device = *d.Services.GetDevice();
        if (!m_Shader.Graphics.IsValid() && !LoadFullscreenShader(device, s_Recipe.Package, m_Shader))
            return;
        if (!m_Sampler.IsValid())
            m_Sampler = device.CreateSampler(SamplerDesc::MaterialLinearClamp("FullscreenDrawTwin.LinearClamp"));
        InlineVector<RenderGraph::RGTexture, 4> reads;
        InlineVector<RenderGraph::RGBuffer, 4> bufferReads;
        TwinWrites writes;
        for (const auto& [name, ref] : s_Recipe.Inputs)
        {
            const std::optional<uint32_t> binding = Set0Binding(m_Shader.Meta, name);
            if (!binding)
            {
                ADD_FAILURE() << s_Recipe.Package << " has no set-0 binding " << name;
                return;
            }
            const RenderGraph::RGTexture texture = d.ResolveTexture(ref);
            reads.PushBack(texture);
            DescriptorWrite write{};
            write.Binding = *binding;
            write.Type = DescriptorType::CombinedImageSampler;
            write.Texture = d.Frame.PhysicalTexture(texture);
            write.Sampler = m_Sampler;
            writes.PushBack(write);
        }
        for (const auto& [name, ref] : s_Recipe.Buffers)
        {
            const std::optional<uint32_t> binding = Set0Binding(m_Shader.Meta, name);
            if (!binding)
            {
                ADD_FAILURE() << s_Recipe.Package << " has no set-0 binding " << name;
                return;
            }
            const PipelineBufferBindingRG buffer = d.ResolveBuffer(ref);
            bufferReads.PushBack(buffer.Graph);
            DescriptorWrite write{};
            write.Binding = *binding;
            write.Type = LayoutType(m_Shader.Set0.layout, write.Binding);
            write.Buffer = buffer.Buffer;
            write.Offset = buffer.Offset;
            write.Range = buffer.Size;
            writes.PushBack(write);
        }
        const RenderGraph::RGTexture output = d.ResolveTexture(s_Recipe.Output);
        d.Frame.AddPass(
            d.PassName().c_str(), PassPhase::kPostProcess,
            [&reads, &bufferReads, output](RenderGraph::RGPassBuilder& p)
            { DeclareAccesses(p, reads, bufferReads, output); },
            [this, writes](RenderGraph::RGContext& ctx) { Record(ctx, writes); });
    }

  private:
    static void DeclareAccesses(RenderGraph::RGPassBuilder& p, std::span<const RenderGraph::RGTexture> reads,
                                std::span<const RenderGraph::RGBuffer> bufferReads, RenderGraph::RGTexture output)
    {
        for (const RenderGraph::RGTexture texture : reads)
            p.Read(texture, RenderGraph::RGTextureRead::Sampled);
        for (const RenderGraph::RGBuffer buffer : bufferReads)
            p.Read(buffer, RenderGraph::RGBufferRead::Storage);
        RenderGraph::RGAttachmentOps ops{};
        ops.Load = RenderGraph::RGLoadOp::DontCare;
        ops.Store = RenderGraph::RGStoreOp::Store;
        p.AttachColor(0, output, ops);
    }

    // The node writes each buffer alone and its textures through a writer that writes each one alone.
    void Record(RenderGraph::RGContext& ctx, const TwinWrites& writes) const
    {
        IDevice* device = ctx.GetDevice();
        CommandList* cl = ctx.Cmd;
        const PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_Shader.Graphics);
        cl->SetPipeline(pipe);
        PushTheBlockAsZeros(m_Shader.Meta, cl);
        cl->SetViewport(0.0f, 0.0f, static_cast<float>(kTargetExtent), static_cast<float>(kTargetExtent));
        cl->SetScissor(0, 0, kTargetExtent, kTargetExtent);
        const DescriptorSetHandle set =
            device->GetOrCreateDescriptorSet(m_Shader.Set0.layout, writes, m_Shader.Set0.debugName);
        cl->BindDescriptorSet(0, set, pipe);
        cl->Draw(3, 1);
    }

    TwinShader m_Shader;
    SamplerHandle m_Sampler{};
};
FullscreenDrawTwin::Recipe FullscreenDrawTwin::s_Recipe{};

// The AmbientOcclusion node's dispatches at quality high without its temporal pass: prepare, the depth mips, the
// sweep and the blur, each set written as the node writes it. The twin pushes each stage's block as zeros.
class AmbientOcclusionTwin final : public IRenderPipelineNode
{
  public:
    const char* GetTypeName() const override { return "AmbientOcclusionTwin"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override;

  private:
    enum class Stage
    {
        Prepare,
        DepthMip,
        Sweep,
        Blur,
        Count
    };
    static constexpr size_t kStageCount = static_cast<size_t>(Stage::Count);
    enum class Access
    {
        Sampled,
        StorageRead,
        StorageWrite
    };
    struct Binding
    {
        const char* Name = nullptr;
        RenderGraph::RGTexture Texture{};
        Access Usage = Access::Sampled;
        uint32_t Mip = ~0u;
    };
    using Bindings = InlineVector<Binding, 4>;

    void AddDispatch(ViewDeclare& d, Stage stage, const char* name, std::initializer_list<Binding> list,
                     uint32_t width, uint32_t height, const PipelineBufferBindingRG& viewParams);
    static void DeclareAccesses(RenderGraph::RGPassBuilder& p, const Bindings& bindings);
    void Record(RenderGraph::RGContext& ctx, Stage stage, const Bindings& bindings, uint32_t width, uint32_t height,
                const PipelineBufferBindingRG& viewParams) const;

    std::array<TwinShader, kStageCount> m_Shaders{};
    SamplerHandle m_Sampler{};
};

void AmbientOcclusionTwin::DeclareForView(ViewDeclare& d)
{
    IDevice& device = *d.Services.GetDevice();
    static constexpr const char* kPackages[kStageCount] = {
        "Shaders/gtao_prepare.shaderpkg", "Shaders/gtao_depth_mip.shaderpkg", "Shaders/gtao.shaderpkg",
        "Shaders/gtao_blur.shaderpkg"};
    for (size_t stage = 0; stage < kStageCount; ++stage)
    {
        if (!m_Shaders[stage].Compute.IsValid() &&
            !LoadComputeShader(device, kPackages[stage], kGtaoSetName, m_Shaders[stage]))
            return;
    }
    if (!m_Sampler.IsValid())
        m_Sampler = device.CreateSampler(SamplerDesc::PointClamp("AmbientOcclusionTwin.Sampler"));

    const RenderGraph::RGTexture depth = d.ViewOccluderDepthResolved;
    const PipelineBufferBindingRG viewParams = d.ResolveBuffer(Names::Res::ViewParams);
    if (!depth.IsValid() || !viewParams.IsValid())
        return;
    const uint32_t width = d.Frame.Graph().ResourceDesc(depth.Id).Width;
    const uint32_t height = d.Frame.Graph().ResourceDesc(depth.Id).Height;
    const uint32_t mipWidth = std::max(1u, width >> 1);
    const uint32_t mipHeight = std::max(1u, height >> 1);
    constexpr uint32_t kMaxDepthMip = 5;
    uint32_t levels = 1;
    for (uint32_t extent = std::max(mipWidth, mipHeight); extent > 1 && levels < kMaxDepthMip; extent >>= 1)
        ++levels;
    TextureDesc mipDesc = StorageTexture(mipWidth, mipHeight, TextureFormat::R32_FLOAT);
    mipDesc.mipLevels = levels;
    const RenderGraph::RGTexture depthMips = d.Frame.ImportPersistentTexture("AmbientOcclusionTwin.DepthMips", mipDesc);
    const RenderGraph::RGTexture guide =
        d.Frame.CreateTexture("GTAO.Guide", StorageTexture(width, height, TextureFormat::R32G32_FLOAT));
    const RenderGraph::RGTexture rawAO =
        d.Frame.CreateTexture("GTAO.Raw", StorageTexture(width, height, TextureFormat::RGBA8_UNORM));
    const RenderGraph::RGTexture output = d.Frame.ImportPersistentTexture(
        "AmbientOcclusionTwin.Output", StorageTexture(width, height, TextureFormat::RGBA8_UNORM));

    AddDispatch(d, Stage::Prepare, "GTAOPrepare",
                {{"uDepth", depth, Access::Sampled}, {"uGuide", guide, Access::StorageWrite},
                 {"uDepthOut", depthMips, Access::StorageWrite, 0}},
                mipWidth, mipHeight, viewParams);
    static constexpr const char* kMipPassNames[] = {"GTAODepthMip1", "GTAODepthMip2", "GTAODepthMip3",
                                                    "GTAODepthMip4"};
    for (uint32_t mip = 1; mip < levels; ++mip)
        AddDispatch(d, Stage::DepthMip, kMipPassNames[mip - 1],
                    {{"uDepthIn", depthMips, Access::StorageRead, mip - 1},
                     {"uDepthOut", depthMips, Access::StorageWrite, mip}},
                    std::max(1u, mipWidth >> mip), std::max(1u, mipHeight >> mip), viewParams);
    AddDispatch(d, Stage::Sweep, "GTAO",
                {{"uDepth", depth, Access::Sampled}, {"uGuide", guide, Access::Sampled},
                 {"uDepthMips", depthMips, Access::Sampled}, {"uAO", rawAO, Access::StorageWrite}},
                width, height, viewParams);
    AddDispatch(d, Stage::Blur, "GTAOBlur",
                {{"uAOIn", rawAO, Access::Sampled}, {"uDepth", depth, Access::Sampled},
                 {"uGuide", guide, Access::Sampled}, {"uAOOut", output, Access::StorageWrite}},
                width, height, viewParams);
    d.PublishTexture(Names::View::GTAO, output);
}

void AmbientOcclusionTwin::AddDispatch(ViewDeclare& d, Stage stage, const char* name,
                                       std::initializer_list<Binding> list, uint32_t width, uint32_t height,
                                       const PipelineBufferBindingRG& viewParams)
{
    Bindings bindings;
    for (const Binding& entry : list)
        bindings.PushBack(entry);
    d.Frame.AddComputePass(
        d.PassName(name).c_str(), PassPhase::kDefault,
        [&bindings](RenderGraph::RGPassBuilder& p) { DeclareAccesses(p, bindings); },
        [this, stage, bindings, width, height, viewParams](RenderGraph::RGContext& ctx)
        { Record(ctx, stage, bindings, width, height, viewParams); });
}

// The node's accesses: each binding reads or writes its texture, or the one mip that the binding names.
void AmbientOcclusionTwin::DeclareAccesses(RenderGraph::RGPassBuilder& p, const Bindings& bindings)
{
    for (const Binding& entry : bindings)
    {
        RenderGraph::RGRange range{};
        if (entry.Mip != ~0u)
        {
            range.BaseMip = entry.Mip;
            range.MipCount = 1;
        }
        if (entry.Usage == Access::StorageWrite)
            p.Write(entry.Texture, RenderGraph::RGTextureWrite::Storage, range);
        else if (entry.Usage == Access::Sampled)
            p.Read(entry.Texture, RenderGraph::RGTextureRead::Sampled, range);
        else
            p.Read(entry.Texture, RenderGraph::RGTextureRead::Storage, range);
    }
}

void AmbientOcclusionTwin::Record(RenderGraph::RGContext& ctx, Stage stage, const Bindings& bindings,
                                  uint32_t width, uint32_t height, const PipelineBufferBindingRG& viewParams) const
{
    IDevice* device = ctx.GetDevice();
    CommandList* cl = ctx.Cmd;
    const TwinShader& shader = m_Shaders[static_cast<size_t>(stage)];
    const PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(shader.Compute);
    const DescriptorSetHandle set = device->CreateDescriptorSet(shader.Set0);
    if (const std::optional<uint32_t> slot = Set0Binding(shader.Meta, "ViewParams"))
        device->UpdateBufferBinding(set, *slot, viewParams.Buffer, viewParams.Offset, viewParams.Size);
    for (const Binding& entry : bindings)
    {
        const uint32_t slot = Set0Binding(shader.Meta, entry.Name).value_or(0);
        if (entry.Usage == Access::Sampled)
            device->UpdateCombinedImageSamplerBinding(set, slot, ctx.GetTexture(entry.Texture), m_Sampler);
        else if (entry.Mip != ~0u)
            device->UpdateStorageImageBinding(set, slot, ctx.GetOrCreatePooledMipView(entry.Texture, entry.Mip));
        else
            device->UpdateStorageImageBinding(set, slot, ctx.GetTexture(entry.Texture));
    }
    cl->SetPipeline(pipe);
    PushTheBlockAsZeros(shader.Meta, cl);
    cl->BindDescriptorSet(0, set, pipe);
    cl->Dispatch((width + kGtaoGroupEdge - 1) / kGtaoGroupEdge, (height + kGtaoGroupEdge - 1) / kGtaoGroupEdge, 1);
}

// What a run of steady frames recorded: the requests of each counted frame's Execute and Declare on this thread, and
// the passes of the last frame.
struct SteadyFrames
{
    std::vector<uint64_t> Requests;
    std::vector<uint64_t> DeclareRequests;
    std::vector<std::string> PassNames;
    // The resources that the last pass of the last frame reads, by name, sorted.
    std::vector<std::string> LastPassReads;
    size_t LivePasses = 0;
};

RenderPipelineBlueprint::Pass MakeStage(const char* id, const char* type, std::string json)
{
    RenderPipelineBlueprint::Pass pass;
    pass.id = id;
    pass.type = type;
    pass.enabled = true;
    pass.perView = true;
    pass.passJson = std::move(json);
    return pass;
}

// What runs before the source node, and what the view's settings turn on.
enum class ViewSetup
{
    // The source node only.
    Plain,
    // A ViewParamsUpload node first: it publishes ViewParams as a range of the frame's upload ring.
    ViewParams,
    // The ViewParamsUpload node, and ambient occlusion on: the pipeline's output "AO" is the stage's View.GTAO.
    AmbientOcclusion
};

// Declares and executes kWarmFrames + kCountedFrames frames of a pipeline that runs `setup`, the source node, then
// `stage`. With `bufferIsOutput`, the source's storage buffer is an output too, so a stage that writes only that buffer
// is not culled. `afterFrame` runs after each frame's GPU work is done.
SteadyFrames RunSteadyFrames(IDevice& device, const RenderPipelineBlueprint::Pass& stage, ViewSetup setup,
                             bool bufferIsOutput = false, const std::function<void()>& afterFrame = {})
{
    const bool ambientOcclusion = setup == ViewSetup::AmbientOcclusion;
    SteadyFrames result;
    RenderServices rs;
    EXPECT_TRUE(rs.Initialize(&device));
    const ViewId viewId = rs.Views().AllocateView("NodeDispatchSetView", rs.Views().AllocateCamera("NodeDispatchSetCam"));
    rs.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    if (ambientOcclusion)
    {
        PostProcessSettings settings{};
        settings.AOIntensity = 1.0f;
        rs.Views().SetViewPostProcessOverride(viewId, settings);
    }

    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    EXPECT_TRUE(registry.Register("DispatchSource", [] { return std::make_unique<DispatchSourceNode>(); }, true));
    EXPECT_TRUE(registry.Register("ComputeDispatchTwin", [] { return std::make_unique<ComputeDispatchTwin>(); }, true));
    EXPECT_TRUE(registry.Register("FullscreenDrawTwin", [] { return std::make_unique<FullscreenDrawTwin>(); }, true));
    EXPECT_TRUE(
        registry.Register("AmbientOcclusionTwin", [] { return std::make_unique<AmbientOcclusionTwin>(); }, true));

    RenderPipelineBlueprint bp;
    bp.pipelineName = "NodeDispatchSet";
    if (setup != ViewSetup::Plain)
        bp.passes.push_back(MakeStage("Params", "ViewParamsUpload", R"({"buffer":"ViewParams"})"));
    bp.passes.push_back(MakeStage("Source", "DispatchSource", "{}"));
    bp.passes.push_back(stage);
    if (ambientOcclusion)
        bp.outputs.push_back({"AO", Names::View::GTAO});
    RenderPipelineInstance instance(rs, registry);
    instance.SetBlueprint(bp);

    RenderGraph::Test::FramePools pools(&device, kUploadRingSlots, kUploadRingSlotBytes);
    RenderGraph::RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    for (uint64_t frameIndex = 0; frameIndex < kWarmFrames + kCountedFrames; ++frameIndex)
    {
        frame.BeginFrame(frameIndex);
        const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
            "NodeDispatchSet.Color", Texture2D(TextureFormat::RGBA8_UNORM, TextureUsage::RenderTarget | TextureUsage::ShaderResource));
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "NodeDispatchSet.Depth", Texture2D(TextureFormat::D32_FLOAT, TextureUsage::DepthStencil | TextureUsage::ShaderResource));
        SourceResources& source = DispatchSourceNode::s_Resources;
        source.Color = frame.ImportPersistentTexture(
            "NodeDispatchSet.Sampled", Texture2D(TextureFormat::RGBA8_UNORM, TextureUsage::RenderTarget | TextureUsage::ShaderResource));
        source.Depth = depth;
        source.Mask = frame.ImportPersistentTexture(
            "NodeDispatchSet.Mask", Texture2D(TextureFormat::R32_UINT, TextureUsage::UnorderedAccess | TextureUsage::ShaderResource));
        source.Volume = frame.ImportPersistentTexture("NodeDispatchSet.Volume", Volume());
        source.Buffer = frame.ImportPersistentBuffer("NodeDispatchSet.Buffer", InputBuffer());
        source.SecondBuffer = frame.ImportPersistentBuffer("NodeDispatchSet.SecondBuffer", InputBuffer());
        source.ThirdBuffer = frame.ImportPersistentBuffer("NodeDispatchSet.ThirdBuffer", InputBuffer());
        rs.BeginWorldDrawFrame();
        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
        const std::vector<ViewDesc> views(rs.Views().GetViews().begin(), rs.Views().GetViews().end());
        uint64_t declareRequests = 0;
        {
            const Memory::AllocationCountScope declare(Memory::CountWindow::ThisThread);
            instance.Declare(frame, targets, views);
            declareRequests = declare.Count();
        }
        frame.MarkOutput(color);
        frame.MarkOutput(source.Mask);
        frame.MarkOutput(source.Volume);
        if (bufferIsOutput)
            frame.MarkOutput(source.Buffer);
        if (ambientOcclusion)
        {
            const RenderGraph::RGTexture occlusion = instance.GetOutputRG(viewId, "AO");
            EXPECT_TRUE(occlusion.IsValid()) << "frame " << frameIndex << ": the stage published View.GTAO";
            if (occlusion.IsValid())
                frame.MarkOutput(occlusion);
        }
        uint64_t requests = 0;
        {
            const Memory::AllocationCountScope execute(Memory::CountWindow::ThisThread);
            frame.Execute();
            requests = execute.Count();
        }
        device.WaitForIdle();
        if (afterFrame)
            afterFrame();
        if (frameIndex < kWarmFrames)
            continue;
        result.Requests.push_back(requests);
        result.DeclareRequests.push_back(declareRequests);
        const auto& graph = frame.Graph();
        result.PassNames.clear();
        for (uint32_t pass = 0; pass < graph.PassCount(); ++pass)
            result.PassNames.emplace_back(graph.PassName(pass));
        result.LivePasses = graph.LivePassCount();
        result.LastPassReads.clear();
        if (graph.PassCount() == 0)
            continue;
        const auto lastPass = static_cast<RenderGraph::RGPassId>(graph.PassCount() - 1);
        for (const RenderGraph::RGAccessRecord& access : graph.Accesses())
        {
            if (access.Pass == lastPass && graph.HasReadAccess(lastPass, access.Resource))
                result.LastPassReads.emplace_back(graph.ResourceName(access.Resource));
        }
        std::ranges::sort(result.LastPassReads);
        const auto repeated = std::ranges::unique(result.LastPassReads);
        result.LastPassReads.erase(repeated.begin(), repeated.end());
    }
    rs.Shutdown();
    return result;
}

// Runs the node's stage and its twin's stage, then checks that both ran the same passes and that the node's steady
// Execute asked for as much memory as the twin's. A request of the node comes back in every frame. The thread's
// scratch arena can take one block at its bookkeeping close in either run, so each run's least frame is compared.
void ExpectTheNodeAsksWhatItsTwinAsks(const RenderPipelineBlueprint::Pass& node,
                                      const RenderPipelineBlueprint::Pass& twin, bool ambientOcclusion)
{
    IDevice* device = SharedHeadlessDevice();
    ASSERT_NE(device, nullptr);
    const ViewSetup setup = ambientOcclusion ? ViewSetup::AmbientOcclusion : ViewSetup::Plain;
    const SteadyFrames nodeFrames = RunSteadyFrames(*device, node, setup);
    const SteadyFrames twinFrames = RunSteadyFrames(*device, twin, setup);
    ASSERT_EQ(nodeFrames.Requests.size(), kCountedFrames);
    ASSERT_EQ(twinFrames.Requests.size(), kCountedFrames);
    ASSERT_FALSE(nodeFrames.PassNames.empty());
    EXPECT_EQ(nodeFrames.PassNames, twinFrames.PassNames) << "the twin runs the node's passes";
    EXPECT_EQ(nodeFrames.LivePasses, nodeFrames.PassNames.size()) << "no pass of the node is culled";
    EXPECT_EQ(twinFrames.LivePasses, twinFrames.PassNames.size()) << "no pass of the twin is culled";
    for (size_t frame = 0; frame < kCountedFrames; ++frame)
    {
        const std::string suffix = "_requests_frame_" + std::to_string(frame);
        ::testing::Test::RecordProperty(node.id + ".node" + suffix, std::to_string(nodeFrames.Requests[frame]));
        ::testing::Test::RecordProperty(node.id + ".twin" + suffix, std::to_string(twinFrames.Requests[frame]));
    }
    // The node's requests are made in Engine.dll; the skip marks the calling test as skipped.
    if (const std::string_view why = Rendering::Testing::EngineAllocationCountSkipReason(*device); !why.empty())
        GTEST_SKIP() << why;
    const uint64_t nodeSteady = std::ranges::min(nodeFrames.Requests);
    const uint64_t twinSteady = std::ranges::min(twinFrames.Requests);
    EXPECT_EQ(nodeSteady, twinSteady) << "a steady Execute of the node asked for "
                                      << static_cast<int64_t>(nodeSteady - twinSteady)
                                      << " more requests than its twin over " << nodeFrames.PassNames.size()
                                      << " passes";
}

// A ComputeShader stage that reads a buffer and a sampled texture and writes its target image, with or without idle
// elision.
RenderPipelineBlueprint::Pass ShadowResolveStage(bool idleElide)
{
    return MakeStage("Shadows", "ComputeShader",
                     std::string(R"({"id":"Shadows","type":"ComputeShader",)") +
                         (idleElide ? R"("idleElide":true,)" : "") +
                         R"("shaderPkg":"Shaders/screen_space_shadow_resolve.shaderpkg","inputs":{"uDepth":")" +
                         kSampledDepth + R"("},"inputUsages":{"uDepth":"Sampled"},"buffers":{"Visibility":")" +
                         kStorageBuffer + R"("},"targetTexture":")" + kMaskTarget +
                         R"(","dispatch":{"x":1,"y":1,"z":1}})");
}
} // namespace

// The AmbientOcclusion node makes each stage's set from the description it keeps, not from a copy of the layout.
TEST(NodeDispatchSet, AnAmbientOcclusionDispatchAsksNoMemoryOfItsOwn)
{
    if (!SharedHeadlessDevice())
        GTEST_SKIP() << "No Vulkan device available";
    ExpectTheNodeAsksWhatItsTwinAsks(MakeStage("AO", "AmbientOcclusion", R"({"quality":"high","temporal":false})"),
                                     MakeStage("AO", "AmbientOcclusionTwin", "{}"), true);
}

// A FullscreenShader node that samples textures only makes its set from the description it keeps.
TEST(NodeDispatchSet, AFullscreenDrawOfTexturesAsksNoMemoryOfItsOwn)
{
    if (!SharedHeadlessDevice())
        GTEST_SKIP() << "No Vulkan device available";
    FullscreenDrawTwin::s_Recipe = {"Shaders/copy.shaderpkg", {{"uTex", kSampledColor}}, {}, "View.Color"};
    ExpectTheNodeAsksWhatItsTwinAsks(
        MakeStage("Copy", "FullscreenShader",
                  std::string(R"({"id":"Copy","type":"FullscreenShader","inputs":{"uTex":")") + kSampledColor +
                      R"("},"output":"View.Color","shaderPkg":"Shaders/copy.shaderpkg"})"),
        MakeStage("Copy", "FullscreenDrawTwin", "{}"), false);
}

// A ComputeShader node writes a buffer with its range, a sampled texture and its target image into its set without a
// list of its own. A target ref whose last name is longer than any inline string binds under the "TargetTexture"
// fallback without a string of its own.
TEST(NodeDispatchSet, AComputeDispatchAsksNoMemoryOfItsOwn)
{
    if (!SharedHeadlessDevice())
        GTEST_SKIP() << "No Vulkan device available";
    using Role = ComputeDispatchTwin::Role;
    ComputeDispatchTwin::s_Recipe = {"Shaders/screen_space_shadow_resolve.shaderpkg",
                                     {{"Visibility", kStorageBuffer, Role::BufferInput},
                                      {"uDepth", kSampledDepth, Role::SampledInput},
                                      {"uMask", kMaskTarget, Role::Target}}};
    ExpectTheNodeAsksWhatItsTwinAsks(ShadowResolveStage(false), MakeStage("Shadows", "ComputeDispatchTwin", "{}"),
                                     false);

    ComputeDispatchTwin::s_Recipe = {"Shaders/volumetric_clouds_noise_normalize.shaderpkg",
                                     {{"NoiseMinMax", kStorageBuffer, Role::BufferInput},
                                      {"TargetTexture", kVolumeTarget, Role::ReadWriteTarget}}};
    ExpectTheNodeAsksWhatItsTwinAsks(
        MakeStage("Normalize", "ComputeShader",
                  std::string(R"({"id":"Normalize","type":"ComputeShader",)"
                              R"("shaderPkg":"Shaders/volumetric_clouds_noise_normalize.shaderpkg",)"
                              R"("buffers":{"NoiseMinMax":")") +
                      kStorageBuffer + R"("},"targetTexture":")" + kVolumeTarget +
                      R"(","targetTextureReadWrite":true,"dispatch":{"x":1,"y":1,"z":1}})"),
        MakeStage("Normalize", "ComputeDispatchTwin", "{}"), false);
}

// A ComputeShader node with idle elision keeps the input record of its view's gate between frames, so a steady
// Declare asks for as much memory as the same node without idle elision. These frames do not allow elision, so both
// nodes declare their pass and the counts differ only by the gate.
TEST(NodeDispatchSet, AnIdleElisionComputeDeclareAsksNoMemoryForItsInputRecord)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    const SteadyFrames eliding = RunSteadyFrames(*device, ShadowResolveStage(true), ViewSetup::Plain);
    const SteadyFrames plain = RunSteadyFrames(*device, ShadowResolveStage(false), ViewSetup::Plain);
    ASSERT_EQ(eliding.DeclareRequests.size(), kCountedFrames);
    ASSERT_EQ(plain.DeclareRequests.size(), kCountedFrames);
    ASSERT_FALSE(plain.PassNames.empty());
    EXPECT_EQ(eliding.PassNames, plain.PassNames) << "control: the node with idle elision declares its pass";
    for (size_t frame = 0; frame < kCountedFrames; ++frame)
    {
        const std::string suffix = "_declare_requests_frame_" + std::to_string(frame);
        RecordProperty("Shadows.idleElide" + suffix, std::to_string(eliding.DeclareRequests[frame]));
        RecordProperty("Shadows.plain" + suffix, std::to_string(plain.DeclareRequests[frame]));
    }
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const uint64_t elidingSteady = std::ranges::min(eliding.DeclareRequests);
    const uint64_t plainSteady = std::ranges::min(plain.DeclareRequests);
    EXPECT_EQ(elidingSteady, plainSteady) << "a steady Declare of the node with idle elision asked for "
                                          << static_cast<int64_t>(elidingSteady - plainSteady)
                                          << " more requests than the same node without it";
}

// A ComputeShader node keeps the lists of its bindings in the frame's arena, so a steady Declare of a node with two
// sampled inputs and three buffers, an input and a buffer under names longer than any inline string, asks for as
// much memory as its twin. The pass reads what the node declared, and the dispatch writes each binding of its shader
// from the lists.
TEST(NodeDispatchSet, AComputeDeclareAsksNoMemoryForItsBindingLists)
{
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    using Role = ComputeDispatchTwin::Role;
    ComputeDispatchTwin::s_Recipe = {"Shaders/screen_space_shadow_resolve.shaderpkg",
                                     {{"Visibility", kStorageBuffer, Role::BufferInput},
                                      {"SecondBuffer", kSecondStorageBuffer, Role::UnboundBufferInput},
                                      {kLongBindingName, kThirdStorageBuffer, Role::UnboundBufferInput},
                                      {"uDepth", kSampledDepth, Role::SampledInput},
                                      {kLongInputName, kSampledColor, Role::UnboundTextureInput},
                                      {"uMask", kMaskTarget, Role::Target}}};
    const RenderPipelineBlueprint::Pass node = MakeStage(
        "Shadows", "ComputeShader",
        std::string(R"({"id":"Shadows","type":"ComputeShader",)"
                    R"("shaderPkg":"Shaders/screen_space_shadow_resolve.shaderpkg","inputs":{"uDepth":")") +
            kSampledDepth + R"(",")" + kLongInputName + R"(":")" + kSampledColor +
            R"("},"inputUsages":{"uDepth":"Sampled"},"buffers":{"Visibility":")" + kStorageBuffer +
            R"(","SecondBuffer":")" + kSecondStorageBuffer + R"(",")" + kLongBindingName + R"(":")" +
            kThirdStorageBuffer + R"("},"targetTexture":")" + kMaskTarget + R"(","dispatch":{"x":1,"y":1,"z":1}})");

    std::vector<std::string> warnings;
    SteadyFrames nodeFrames;
    {
        const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("NodeDispatchSet: the capture sees this warning");
        nodeFrames = RunSteadyFrames(*device, node, ViewSetup::Plain);
        Logger::Log::Flush();
    }
    const SteadyFrames twinFrames =
        RunSteadyFrames(*device, MakeStage("Shadows", "ComputeDispatchTwin", "{}"), ViewSetup::Plain);
    ASSERT_EQ(nodeFrames.DeclareRequests.size(), kCountedFrames);
    ASSERT_EQ(twinFrames.DeclareRequests.size(), kCountedFrames);
    ASSERT_FALSE(nodeFrames.PassNames.empty());
    EXPECT_EQ(nodeFrames.PassNames, twinFrames.PassNames) << "the twin runs the node's passes";
    const std::vector<std::string> declaredReads = {"NodeDispatchSet.Buffer", "NodeDispatchSet.Depth",
                                                    "NodeDispatchSet.Sampled", "NodeDispatchSet.SecondBuffer",
                                                    "NodeDispatchSet.ThirdBuffer"};
    EXPECT_EQ(nodeFrames.LastPassReads, declaredReads) << "the node's pass reads its two inputs and its three buffers";
    EXPECT_EQ(twinFrames.LastPassReads, declaredReads) << "the twin's pass reads what the node's reads";
    const auto logged = [&warnings](std::string_view text)
    { return std::ranges::any_of(warnings, [text](const std::string& line) { return line.find(text) != std::string::npos; }); };
    ASSERT_TRUE(logged("the capture sees this warning")) << "control: the capture is live";
    EXPECT_FALSE(logged("auto-bound safe defaults")) << "the dispatch wrote each binding of its shader from its lists";

    for (size_t frame = 0; frame < kCountedFrames; ++frame)
    {
        const std::string suffix = "_declare_requests_frame_" + std::to_string(frame);
        RecordProperty("Shadows.node" + suffix, std::to_string(nodeFrames.DeclareRequests[frame]));
        RecordProperty("Shadows.twin" + suffix, std::to_string(twinFrames.DeclareRequests[frame]));
    }
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const uint64_t nodeSteady = std::ranges::min(nodeFrames.DeclareRequests);
    const uint64_t twinSteady = std::ranges::min(twinFrames.DeclareRequests);
    EXPECT_EQ(nodeSteady, twinSteady) << "a steady Declare of the node asked for "
                                      << static_cast<int64_t>(nodeSteady - twinSteady)
                                      << " more requests than its twin";
}

// A FullscreenShader node writes its uniform buffer, with its range, into its set without a list of its own.
TEST(NodeDispatchSet, AFullscreenDrawOfABufferAsksNoMemoryOfItsOwn)
{
    if (!SharedHeadlessDevice())
        GTEST_SKIP() << "No Vulkan device available";
    FullscreenDrawTwin::s_Recipe = {"Shaders/heat_distortion.shaderpkg",
                                    {{"uDepth", kSampledDepth}, {"uSceneColor", kSampledColor}},
                                    {{"ViewParams", kUniformBuffer}},
                                    "View.Color"};
    ExpectTheNodeAsksWhatItsTwinAsks(
        MakeStage("Heat", "FullscreenShader",
                  std::string(R"({"id":"Heat","type":"FullscreenShader","inputs":{"uDepth":")") + kSampledDepth +
                      R"(","uSceneColor":")" + kSampledColor +
                      R"("},"inputUsages":{"uDepth":"Sampled"},"buffers":{"ViewParams":")" + kUniformBuffer +
                      R"("},"bufferUsages":{"ViewParams":"ConstantBuffer"},"output":"View.Color",)"
                      R"("shaderPkg":"Shaders/heat_distortion.shaderpkg"})"),
        MakeStage("Heat", "FullscreenDrawTwin", "{}"), false);
}

// A fullscreen node and a compute node whose shaders declare a push-constant block, with no JSON push defaults and
// no post-process overrides, push the block before each draw and dispatch: the validation layer reports no 08601.
TEST(NodeDispatchSet, ANodeWithNoPushDefaultsStillPushesItsShadersBlock)
{
    // The test's own device asks for the validation layer: the shared device does not.
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableDebugLayer = true;
    desc.enableDynamicRendering = true;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(desc);
    if (device && !device->Initialize(desc))
        device.reset();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    device->ResetValidationStats();
    const SteadyFrames draw = RunSteadyFrames(
        *device,
        MakeStage("Heat", "FullscreenShader",
                  std::string(R"({"id":"Heat","type":"FullscreenShader","inputs":{"uDepth":")") + kSampledDepth +
                      R"(","uSceneColor":")" + kSampledColor +
                      R"("},"inputUsages":{"uDepth":"Sampled"},"buffers":{"ViewParams":")" + kUniformBuffer +
                      R"("},"bufferUsages":{"ViewParams":"ConstantBuffer"},"output":"View.Color",)"
                      R"("shaderPkg":"Shaders/heat_distortion.shaderpkg"})"),
        ViewSetup::Plain);
    const SteadyFrames dispatch = RunSteadyFrames(
        *device,
        MakeStage("Snapshot", "ComputeShader",
                  std::string(R"({"id":"Snapshot","type":"ComputeShader",)"
                              R"("shaderPkg":"Shaders/pre_exposure_snapshot.shaderpkg","buffers":{"state":")") +
                      kStorageBuffer +
                      R"("},"bufferUsages":{"state":"StorageReadWrite"},"dispatch":{"x":1,"y":1,"z":1}})"),
        ViewSetup::Plain, true);
    EXPECT_EQ(draw.LivePasses, 1u) << "control: the draw is not culled";
    EXPECT_EQ(dispatch.LivePasses, 1u) << "control: the dispatch is not culled";
    device->WaitForIdle();
    const ValidationStats stats = device->GetValidationStats();
    device->Shutdown();
    if (!stats.Enabled)
        GTEST_SKIP() << "the Vulkan validation layer is not installed: the pushes went unchecked";
    // A push that the layer refuses (wrong stages, offset or size) is not a push of the block.
    for (const ValidationVuidStat& v : stats.Vuids)
    {
        EXPECT_EQ(v.Vuid.find("-08601"), std::string::npos) << v.Vuid << " x" << v.Count << ": " << v.FirstMessage;
        EXPECT_EQ(v.Vuid.find("vkCmdPushConstants"), std::string::npos)
            << v.Vuid << " x" << v.Count << ": " << v.FirstMessage;
    }
}

#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN
namespace
{
// The work of one frame on the sets that the device made under a shader node's set name.
struct NodeSetWork
{
    uint32_t Creates = 0;
    // Of Creates, the sets made from the frame's transient pool, for one frame.
    uint32_t TransientCreates = 0;
    // Descriptors written into such a set: one for each update.
    uint32_t Writes = 0;
    std::vector<TextureHandle> WrittenTextures;
};

// True while this thread is inside a batch update, whose updates the device counts once.
thread_local bool t_InDescriptorBatch = false;

// A Vulkan device that counts the sets it makes under a shader node's set name and the descriptors written into them.
class NodeSetCountingDevice final : public VulkanDevice
{
  public:
    DescriptorSetHandle CreateDescriptorSet(const DescriptorSetDesc& desc) override
    {
        const DescriptorSetHandle set = VulkanDevice::CreateDescriptorSet(desc);
        const bool nodeSet = desc.debugName && (std::strcmp(desc.debugName, kFullscreenSetName) == 0 ||
                                                std::strcmp(desc.debugName, kComputeSetName) == 0);
        if (nodeSet && set.IsValid())
        {
            const std::lock_guard lock(m_Mutex);
            ++m_Frame.Creates;
            m_Frame.TransientCreates += desc.transient ? 1u : 0u;
            m_NodeSets.push_back(set);
        }
        return set;
    }

    void UpdateDescriptorSet(DescriptorSetHandle set, const DescriptorSetUpdate& update) override
    {
        if (!t_InDescriptorBatch)
            Count(set, std::span(&update, 1));
        VulkanDevice::UpdateDescriptorSet(set, update);
    }

    void UpdateDescriptorSetBatch(DescriptorSetHandle set, std::span<const DescriptorSetUpdate> updates) override
    {
        Count(set, updates);
        t_InDescriptorBatch = true;
        VulkanDevice::UpdateDescriptorSetBatch(set, updates);
        t_InDescriptorBatch = false;
    }

    // The work since the last call.
    NodeSetWork TakeFrame()
    {
        const std::lock_guard lock(m_Mutex);
        return std::exchange(m_Frame, NodeSetWork{});
    }

  private:
    void Count(DescriptorSetHandle set, std::span<const DescriptorSetUpdate> updates)
    {
        const std::lock_guard lock(m_Mutex);
        if (std::ranges::find(m_NodeSets, set) == m_NodeSets.end())
            return;
        m_Frame.Writes += static_cast<uint32_t>(updates.size());
        for (const DescriptorSetUpdate& update : updates)
            m_Frame.WrittenTextures.insert(m_Frame.WrittenTextures.end(), update.textures.begin(),
                                           update.textures.end());
    }

    std::mutex m_Mutex;
    std::vector<DescriptorSetHandle> m_NodeSets;
    NodeSetWork m_Frame;
};

std::unique_ptr<NodeSetCountingDevice> MakeNodeSetCountingDevice()
{
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableSwapchain = false;
    desc.enableDebugLayer = false;
    desc.enableDynamicRendering = true;
    auto device = std::make_unique<NodeSetCountingDevice>();
    if (!device->Initialize(desc))
        return nullptr;
    return device;
}

// The texture that the copy stage samples: a pass clears it to s_Color, then the node publishes it.
struct ClearedSourceNode final : IRenderPipelineNode
{
    static RenderGraph::RGTexture s_Texture;
    static ColorLinear s_Color;

    const char* GetTypeName() const override { return "ClearedSource"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override
    {
        d.Frame.AddPass(
            d.PassName().c_str(), PassPhase::kDefault,
            [](RenderGraph::RGPassBuilder& p)
            {
                RenderGraph::RGAttachmentOps ops{};
                ops.Load = RenderGraph::RGLoadOp::Clear;
                ops.Clear.Color = s_Color;
                p.AttachColor(0, s_Texture, ops);
            },
            [](RenderGraph::RGContext&) {});
        d.PublishTexture(kSampledColor, s_Texture);
    }
};
RenderGraph::RGTexture ClearedSourceNode::s_Texture{};
ColorLinear ClearedSourceNode::s_Color{};

// The RGBA8 texel at the center of a kTargetExtent square texture that the last frame left in the shader-read layout.
std::array<uint8_t, 4> ReadCenterTexel(IDevice& device, TextureHandle texture)
{
    std::array<uint8_t, 4> texel{};
    const size_t bytes = static_cast<size_t>(kTargetExtent) * kTargetExtent * 4u;
    const BufferHandle readback = device.CreateReadbackBuffer(bytes);
    if (!readback.IsValid())
        return texel;
    auto commandList = device.CreateCommandList(IDevice::QueueType::Graphics);
    commandList->Begin();
    commandList->Barrier(
        ResourceBarrier::CreateTextureBarrier(texture, ResourceState::ShaderResource, ResourceState::CopySource));
    commandList->CopyTextureToBuffer(texture, readback, kTargetExtent, kTargetExtent);
    commandList->Barrier(
        ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopySource, ResourceState::ShaderResource));
    commandList->End();
    device.ExecuteCommandLists({commandList.get()});
    device.WaitForIdle();
    if (const auto* pixels = static_cast<const uint8_t*>(device.MapBuffer(readback)))
    {
        const size_t center = (static_cast<size_t>(kTargetExtent / 2) * kTargetExtent + kTargetExtent / 2) * 4u;
        std::memcpy(texel.data(), pixels + center, texel.size());
        device.UnmapBuffer(readback);
    }
    device.DestroyBuffer(readback);
    return texel;
}
} // namespace

// A fullscreen node and a compute node whose inputs stay the same bind the set of their first frame: a still frame
// makes no set and writes no descriptor for them.
TEST(NodeDispatchSet, AStillFrameMakesAndWritesNoSetOfAShaderNode)
{
    const std::unique_ptr<NodeSetCountingDevice> device = MakeNodeSetCountingDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    const RenderPipelineBlueprint::Pass fullscreen = MakeStage(
        "Heat", "FullscreenShader",
        std::string(R"({"id":"Heat","type":"FullscreenShader","inputs":{"uDepth":")") + kSampledDepth +
            R"(","uSceneColor":")" + kSampledColor +
            R"("},"inputUsages":{"uDepth":"Sampled"},"buffers":{"ViewParams":")" + kUniformBuffer +
            R"("},"bufferUsages":{"ViewParams":"ConstantBuffer"},"output":"View.Color",)"
            R"("shaderPkg":"Shaders/heat_distortion.shaderpkg"})");
    for (const RenderPipelineBlueprint::Pass& stage : {fullscreen, ShadowResolveStage(false)})
    {
        std::vector<NodeSetWork> work;
        const SteadyFrames frames =
            RunSteadyFrames(*device, stage, ViewSetup::Plain, false, [&] { work.push_back(device->TakeFrame()); });
        ASSERT_EQ(work.size(), kWarmFrames + kCountedFrames) << stage.id;
        EXPECT_EQ(frames.LivePasses, 1u) << stage.id << ": control: the node's pass is not culled";
        EXPECT_GE(work.front().Creates, 1u) << stage.id << ": control: the first frame makes the node's set";
        for (size_t frame = kWarmFrames; frame < work.size(); ++frame)
        {
            EXPECT_EQ(work[frame].Creates, 0u) << stage.id << " frame " << frame << ": sets made";
            EXPECT_EQ(work[frame].Writes, 0u) << stage.id << " frame " << frame << ": descriptors written";
        }
    }
    device->Shutdown();
}

// A fullscreen node and a compute node that bind ViewParams, a range of the frame's upload ring, make their set for
// one frame in each frame: the range moves, so the device keeps no set of theirs.
TEST(NodeDispatchSet, ANodeThatBindsAnUploadRingRangeMakesOneTransientSetEachFrame)
{
    const std::unique_ptr<NodeSetCountingDevice> device = MakeNodeSetCountingDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    const std::string viewParams = Names::Res::ViewParams;
    const RenderPipelineBlueprint::Pass fullscreen = MakeStage(
        "Heat", "FullscreenShader",
        std::string(R"({"id":"Heat","type":"FullscreenShader","inputs":{"uDepth":")") + kSampledDepth +
            R"(","uSceneColor":")" + kSampledColor +
            R"("},"inputUsages":{"uDepth":"Sampled"},"buffers":{"ViewParams":")" + viewParams +
            R"("},"bufferUsages":{"ViewParams":"ConstantBuffer"},"output":"View.Color",)"
            R"("shaderPkg":"Shaders/heat_distortion.shaderpkg"})");
    // The cull writes its two lists into the source's buffers. Its other bindings read the zeroed placeholder buffer,
    // so it reads no light.
    const RenderPipelineBlueprint::Pass compute = MakeStage(
        "Cull", "ComputeShader",
        std::string(R"({"id":"Cull","type":"ComputeShader","shaderPkg":"Shaders/clustered_light_cull.shaderpkg",)"
                    R"("buffers":{"LightIndexBuffer":")") +
            kStorageBuffer + R"(","ClusterBuffer":")" + kSecondStorageBuffer + R"(","ViewParams":")" + viewParams +
            R"("},"bufferUsages":{"LightIndexBuffer":"StorageWrite","ClusterBuffer":"StorageWrite",)"
            R"("ViewParams":"ConstantBuffer"},"dispatch":{"x":1,"y":1,"z":1}})");
    for (const RenderPipelineBlueprint::Pass& stage : {fullscreen, compute})
    {
        std::vector<NodeSetWork> work;
        const SteadyFrames frames = RunSteadyFrames(*device, stage, ViewSetup::ViewParams, true,
                                                    [&] { work.push_back(device->TakeFrame()); });
        ASSERT_EQ(work.size(), kWarmFrames + kCountedFrames) << stage.id;
        EXPECT_EQ(frames.LivePasses, 1u) << stage.id << ": control: the node's pass is not culled";
        for (size_t frame = kWarmFrames; frame < work.size(); ++frame)
        {
            EXPECT_EQ(work[frame].TransientCreates, 1u)
                << stage.id << " frame " << frame << ": sets made for one frame";
            EXPECT_EQ(work[frame].Creates - work[frame].TransientCreates, 0u)
                << stage.id << " frame " << frame << ": sets that the device keeps";
        }
    }
    device->Shutdown();
}

// A resized input is a new texture: the fullscreen node makes a set that names it, and the picture shows the new
// input, not the texture of the set that the node bound before.
TEST(NodeDispatchSet, AResizedInputGetsASetThatNamesTheNewTexture)
{
    const std::unique_ptr<NodeSetCountingDevice> device = MakeNodeSetCountingDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    const ViewId viewId = rs.Views().AllocateView("NodeDispatchSetResizeView", rs.Views().AllocateCamera("ResizeCam"));
    rs.Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());
    RenderPipelineNodeRegistry registry;
    Nodes::RegisterEngineNodeTypes(registry);
    ASSERT_TRUE(registry.Register("ClearedSource", [] { return std::make_unique<ClearedSourceNode>(); }, true));
    RenderPipelineBlueprint bp;
    bp.pipelineName = "NodeDispatchSetResize";
    bp.passes.push_back(MakeStage("Source", "ClearedSource", "{}"));
    bp.passes.push_back(MakeStage("Copy", "FullscreenShader",
                                  std::string(R"({"id":"Copy","type":"FullscreenShader","inputs":{"uTex":")") +
                                      kSampledColor + R"("},"output":"View.Color","shaderPkg":"Shaders/copy.shaderpkg"})"));
    RenderPipelineInstance instance(rs, registry);
    instance.SetBlueprint(bp);

    constexpr uint64_t kFramesBeforeResize = 3;
    constexpr uint64_t kFrames = kFramesBeforeResize + 2;
    constexpr ColorLinear kRed{1.0f, 0.0f, 0.0f, 1.0f};
    constexpr ColorLinear kGreen{0.0f, 1.0f, 0.0f, 1.0f};
    const TextureUsage sourceUsage = TextureUsage::RenderTarget | TextureUsage::ShaderResource;
    RenderGraph::Test::FramePools pools(device.get(), kUploadRingSlots, kUploadRingSlotBytes);
    RenderGraph::RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    std::vector<NodeSetWork> work;
    std::vector<TextureHandle> sources;
    TextureHandle output{};
    for (uint64_t frameIndex = 0; frameIndex < kFrames; ++frameIndex)
    {
        const bool resized = frameIndex >= kFramesBeforeResize;
        frame.BeginFrame(frameIndex);
        const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
            "NodeDispatchSetResize.Color",
            Texture2D(TextureFormat::RGBA8_UNORM,
                      TextureUsage::RenderTarget | TextureUsage::ShaderResource | TextureUsage::TransferSrc));
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "NodeDispatchSetResize.Depth",
            Texture2D(TextureFormat::D32_FLOAT, TextureUsage::DepthStencil | TextureUsage::ShaderResource));
        TextureDesc sourceDesc = Texture2D(TextureFormat::RGBA8_UNORM, sourceUsage);
        if (resized)
            sourceDesc.width = sourceDesc.height = kTargetExtent / 2;
        ClearedSourceNode::s_Texture = frame.ImportPersistentTexture("NodeDispatchSetResize.Source", sourceDesc);
        ClearedSourceNode::s_Color = resized ? kGreen : kRed;
        rs.BeginWorldDrawFrame();
        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{viewId, color, depth, {}}};
        const std::vector<ViewDesc> views(rs.Views().GetViews().begin(), rs.Views().GetViews().end());
        instance.Declare(frame, targets, views);
        frame.MarkOutput(color, RenderGraph::RGImageLayout::ShaderReadOnly);
        sources.push_back(frame.PhysicalTexture(ClearedSourceNode::s_Texture));
        output = frame.PhysicalTexture(color);
        frame.Execute();
        device->WaitForIdle();
        work.push_back(device->TakeFrame());
    }
    const std::array<uint8_t, 4> texel = ReadCenterTexel(*device, output);
    rs.Shutdown();
    device->Shutdown();

    ASSERT_EQ(work.size(), kFrames);
    ASSERT_NE(sources[kFramesBeforeResize], sources[kFramesBeforeResize - 1]) << "control: the resize made a new texture";
    EXPECT_EQ(work[kFramesBeforeResize - 1].Creates, 0u) << "control: the node keeps its set before the resize";
    EXPECT_EQ(work[kFramesBeforeResize].Creates, 1u) << "the frame of the resize makes a set";
    EXPECT_NE(std::ranges::find(work[kFramesBeforeResize].WrittenTextures, sources[kFramesBeforeResize]),
              work[kFramesBeforeResize].WrittenTextures.end())
        << "the new set names the resized texture";
    EXPECT_EQ(work[kFramesBeforeResize + 1].Creates, 0u) << "the node keeps the new set";
    EXPECT_EQ(texel, (std::array<uint8_t, 4>{0, 255, 0, 255})) << "the picture shows the resized input";
}
#endif
