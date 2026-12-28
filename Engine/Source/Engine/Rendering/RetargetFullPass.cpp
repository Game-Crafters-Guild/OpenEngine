#include "Engine/Rendering/RetargetFullPass.h"
#include "Engine/Rendering/RetargetGPUDataStore.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"

namespace GameEngine { namespace Engine { namespace Renderer {

using namespace GameEngine::Rendering;

namespace
{
constexpr uint32_t kBonePaletteBinding = 3u;

DescriptorSetDesc MakeRetargetFullSetDesc()
{
    // Descriptor set: 4 storage buffers (clip, rig, chars, atlas).
    DescriptorSetDesc desc{};
    desc.transient = true;
    desc.debugName = "RetargetFull_DS0";
    desc.layout.debugName = "RetargetFull_Set0";
    desc.layout.bindings.resize(4);
    for (uint32_t i = 0; i < desc.layout.bindings.size(); ++i)
    {
        DescriptorBinding& b = desc.layout.bindings[i];
        b.binding = i;
        b.type = DescriptorType::StorageBuffer;
        b.count = 1;
        b.shaderStages = kShaderStageCompute;
        b.flags = i == kBonePaletteBinding ? 0u : kDescriptorBindingReadOnlyStorage;
    }
    return desc;
}
} // namespace

void RetargetFullPass::Declare(RenderGraph::RGFrame& frame, RenderGraph::RGBuffer atlas) {
    if (!m_DataStore || m_ComputeShader.empty() || !atlas.IsValid()) return;
    if (m_DataStore->GetActiveCharacterCount() == 0) return;
    frame.AddPass("RetargetFullCompute",
                  static_cast<int32_t>(GameEngine::Rendering::PassPhase::kEarlySetup),
                  [&](RenderGraph::RGPassBuilder& p) { p.Write(atlas); },
                  [this, atlas](RenderGraph::RGContext& ctx)
                  { RecordDispatch(ctx.GetDevice(), ctx.Cmd, ctx.GetBuffer(atlas)); });
}

void RetargetFullPass::RecordDispatch(IDevice* dev, CommandList* cl,
                                      BufferHandle dispatchAtlasBuf) {
    if (!m_DataStore || m_ComputeShader.empty()) return;

    const uint32_t characterCount = m_DataStore->GetActiveCharacterCount();
    if (characterCount == 0) return;

    if (!cl || !dev) return;

    m_DataStore->FlushUploads(*cl);
    m_DataStore->FlushIfDirty();

    // Only the description is shared. The bindings belong to a fresh transient set per dispatch.
    static const DescriptorSetDesc dsDesc = MakeRetargetFullSetDesc();

    if (!m_PipelineId.IsValid())
    {
        ::GameEngine::Rendering::ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(m_ComputeShader);
        cd.DescriptorSetLayouts.push_back(dev->InternDescriptorSetLayout(dsDesc.layout));
        cd.PushConstants.Size      = sizeof(uint32_t);
        cd.PushConstants.StageMask = kShaderStageCompute;
        cd.DebugName = "RetargetFull_Compute";
        m_PipelineId = dev->InternComputePipeline(cd);
    }
    PipelineHandle pipe = dev->GetOrCreateComputePipeline(m_PipelineId);
    if (!pipe) return;

    cl->SetPipeline(pipe);

    DescriptorSetHandle ds = dev->CreateDescriptorSet(dsDesc);

    auto clipBuf  = m_DataStore->GetClipBuffer();
    auto rigBuf   = m_DataStore->GetRigBuffer();
    auto charsBuf = m_DataStore->GetCharsBuffer();
    auto atlasBuf = dispatchAtlasBuf;

    if (!clipBuf.IsValid() || !rigBuf.IsValid() || !charsBuf.IsValid() || !atlasBuf.IsValid())
        return;

    // Explicit sizes — UpdateStorageBufferBinding doesn't treat range=0 as
    // VK_WHOLE_SIZE in this engine; passing 0 produces an empty bind that
    // reads as zeros in the shader. Atlas is the one exception we leave at 0
    // because the pass's `ComputeTarget` declaration tracks its full extent.
    dev->UpdateStorageBufferBinding(ds, 0, clipBuf,  0, m_DataStore->GetClipUsedBytes());
    dev->UpdateStorageBufferBinding(ds, 1, rigBuf,   0, m_DataStore->GetRigUsedBytes());
    dev->UpdateStorageBufferBinding(ds, 2, charsBuf, m_DataStore->GetCharsOffset(),
                                    characterCount * sizeof(GPURetargetCharacterParams));
    dev->UpdateStorageBufferBinding(ds, kBonePaletteBinding, atlasBuf, 0, 0);

    cl->BindDescriptorSet(0, ds, pipe);
    cl->SetPushConstants(characterCount);
    cl->Dispatch(characterCount, 1, 1);

    m_DataStore->MarkDispatchScheduledThisFrame();
}

}}} // namespace GameEngine::Engine::Renderer
