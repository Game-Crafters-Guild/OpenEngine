#include "Engine/Rendering/AnimationComputePass.h"
#include "Engine/Rendering/GPUAnimationDataStore.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"

namespace GameEngine { namespace Engine { namespace Renderer {

using namespace GameEngine::Rendering;

namespace
{
DescriptorSetDesc MakeAnimComputeSetDesc()
{
    // The shader declares all but binding 5 (the bone palette atlas) `readonly`, so the layout marks them read-only too.
    constexpr uint32_t kBonePaletteBinding = 5;
    DescriptorSetDesc desc{};
    desc.transient = true;
    desc.debugName = "AnimCompute_DS0";
    desc.layout.debugName = "AnimCompute_Set0";
    desc.layout.bindings.resize(kBonePaletteBinding + 1);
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

void AnimationComputePass::Declare(RenderGraph::RGFrame& frame, RenderGraph::RGBuffer atlas) {
    if (!m_DataStore || m_ComputeShader.empty() || !atlas.IsValid()) return;
    // No declare-time instance-count gate: thumbnail/preview worlds queue
    // instances AFTER the main world's declaration (old-arm contract), and
    // RecordDispatch re-checks the live count at exec — an unused dispatch
    // declaration is effectively free.
    frame.AddPass("AnimSkinningCompute",
                  static_cast<int32_t>(GameEngine::Rendering::PassPhase::kEarlySetup),
                  [&](RenderGraph::RGPassBuilder& p) { p.Write(atlas); },
                  [this, atlas](RenderGraph::RGContext& ctx) {
                      RecordDispatch(ctx.GetDevice(), ctx.Cmd, ctx.GetBuffer(atlas));
                  });
}

void AnimationComputePass::DeclareSkipped(RenderGraph::RGFrame& frame, RenderGraph::RGBuffer atlas) {
    if (!m_DataStore || m_ComputeShader.empty() || !atlas.IsValid()) return;
    frame.AddPass("AnimSkinningComputeSkipped",
                  static_cast<int32_t>(GameEngine::Rendering::PassPhase::kEarlySetup),
                  [&](RenderGraph::RGPassBuilder& p) { p.Write(atlas); },
                  [this, atlas](RenderGraph::RGContext& ctx) {
                      RecordSkippedDispatch(ctx.GetDevice(), ctx.Cmd, ctx.GetBuffer(atlas));
                  });
}

void AnimationComputePass::RecordDispatch(IDevice* dev, CommandList* cl,
                                          BufferHandle dispatchAtlasBuf) {
    if (!m_DataStore || m_ComputeShader.empty() || !cl || !dev) return;
    RecordRecords(dev, cl, dispatchAtlasBuf, m_DataStore->FlushInstances());
}

void AnimationComputePass::RecordSkippedDispatch(IDevice* dev, CommandList* cl,
                                                 BufferHandle dispatchAtlasBuf) {
    if (!m_DataStore || m_ComputeShader.empty() || !cl || !dev) return;
    RecordRecords(dev, cl, dispatchAtlasBuf, m_DataStore->FlushSkippedInstances());
}

void AnimationComputePass::RecordRecords(IDevice* dev, CommandList* cl,
                                         BufferHandle dispatchAtlasBuf, uint32_t instanceCount) {
    // Bind and dispatch the records the flush wrote, never the count submitted: the kernel reads
    // each dispatched record, so a record that was not written would be read stale or out of range.
    if (instanceCount == 0) return;

    m_DataStore->FlushUploads(*cl);

    // Only the description is shared. The bindings belong to a fresh transient set per dispatch.
    static const DescriptorSetDesc dsDesc = MakeAnimComputeSetDesc();

    if (!m_PipelineId.IsValid())
    {
        ::GameEngine::Rendering::ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(m_ComputeShader);
        cd.DescriptorSetLayouts.push_back(dev->InternDescriptorSetLayout(dsDesc.layout));
        cd.PushConstants.Size      = sizeof(instanceCount);
        cd.PushConstants.StageMask = kShaderStageCompute;
        cd.DebugName = "AnimSkinning_Compute";
        m_PipelineId = dev->InternComputePipeline(cd);
    }
    PipelineHandle pipe = dev->GetOrCreateComputePipeline(m_PipelineId);
    if (!pipe) return;

    cl->SetPipeline(pipe);

    DescriptorSetHandle ds = dev->CreateDescriptorSet(dsDesc);

    auto skelHeaderBuf = m_DataStore->GetSkeletonHeaderBuffer();
    auto skelDataBuf   = m_DataStore->GetSkeletonDataBuffer();
    auto clipHeaderBuf = m_DataStore->GetClipHeaderBuffer();
    auto clipDataBuf   = m_DataStore->GetClipDataBuffer();
    auto instanceBuf   = m_DataStore->GetInstanceBuffer();
    auto atlasBuf      = dispatchAtlasBuf;

    if (!skelHeaderBuf.IsValid() || !skelDataBuf.IsValid() ||
        !clipHeaderBuf.IsValid() || !clipDataBuf.IsValid() ||
        !instanceBuf.IsValid()   || !atlasBuf.IsValid())
        return;

    // Bind the used byte range of each buffer; the kernel has no bounds check and robust buffer access is off.
    // RecordDispatch returns above when no record was written, so every used-byte count here is above 0.
    // The atlas binds whole: each record names its own write offset.
    dev->UpdateStorageBufferBinding(ds, 0, skelHeaderBuf, 0, m_DataStore->GetSkeletonHeaderUsedBytes());
    dev->UpdateStorageBufferBinding(ds, 1, skelDataBuf,   0, m_DataStore->GetSkeletonDataUsedBytes());
    dev->UpdateStorageBufferBinding(ds, 2, clipHeaderBuf, 0, m_DataStore->GetClipHeaderUsedBytes());
    dev->UpdateStorageBufferBinding(ds, 3, clipDataBuf,   0, m_DataStore->GetClipDataUsedBytes());
    dev->UpdateStorageBufferBinding(ds, 4, instanceBuf,   m_DataStore->GetInstanceBufferOffset(),
                                    instanceCount * sizeof(GPUAnimInstance));
    dev->UpdateStorageBufferBinding(ds, 5, atlasBuf,      0, 0);

    cl->BindDescriptorSet(0, ds, pipe);

    cl->SetPushConstants(instanceCount);
    cl->Dispatch(instanceCount, 1, 1);
}

}}} // namespace GameEngine::Engine::Renderer
