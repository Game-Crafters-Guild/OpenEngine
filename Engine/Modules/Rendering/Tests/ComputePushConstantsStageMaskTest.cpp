#include <gtest/gtest.h>
#include <vector>
#include "Rendering/Core/Device.h"
#include "Rendering/Core/CommandList.h"
#include "TestUtils.h"

using namespace GameEngine::Rendering;

// A tiny compute push constant payload
struct PCCompute { int a; float b; };

TEST(TypedPushConstants, ComputeStageMaskRespected) {
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan; dd.enableDynamicRendering = true;
    auto dev = DeviceFactory::CreateDevice(dd);
    if (!dev || !dev->Initialize(dd)) { GTEST_SKIP() << "Device init failed"; }

    // The blob is produced by the CompileShaders dependency into the build output
    // shader dir; a miss here is a build regression, not an environment condition.
    std::vector<uint8_t> cs;
    ASSERT_TRUE(Tests::ReadSpirvBytes("pc_compute.comp.spv", cs))
        << "pc_compute.comp.spv not found in CompileShaders output";

    PipelineDesc p{}; p.type = PipelineType::Compute; p.debugName = "PCComputeMask";
    p.computeShader = cs;

    PipelineHandle ph = dev->CreatePipeline(p);
    ASSERT_TRUE(ph.IsValid());

    auto cl = dev->CreateCommandList(IDevice::QueueType::Compute);
    ASSERT_TRUE(cl != nullptr);
    cl->Begin();
    cl->SetPipeline(ph);

    // Should use compute-only stage mask based on reflection
    PCCompute pc{ 7, 3.14f };
    cl->SetPushConstants(pc);

    cl->Dispatch(1,1,1);
    cl->End();

    std::vector<CommandList*> lists{ cl.get() };
    dev->ExecuteCommandLists(lists);
    dev->WaitForIdle();

    SUCCEED();
}

// A compute pipeline made with no declared push size records the push-constant block its shader declares: the size of
// the block when it has one, and nothing when it has none. The pipeline layout holds the same range, so a push of the
// recorded size is one the layout accepts.
TEST(TypedPushConstants, ComputeRecordedSizeIsTheShaderBlock) {
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan; dd.enableDynamicRendering = true;
    auto dev = DeviceFactory::CreateDevice(dd);
    if (!dev || !dev->Initialize(dd)) { GTEST_SKIP() << "Device init failed"; }

    std::vector<uint8_t> withBlock;
    ASSERT_TRUE(Tests::ReadSpirvBytes("pc_compute.comp.spv", withBlock));
    PipelineDesc blockDesc{}; blockDesc.type = PipelineType::Compute; blockDesc.debugName = "PCComputeRecordedSize";
    blockDesc.computeShader = withBlock;
    PipelineHandle blockPipeline = dev->CreatePipeline(blockDesc);
    ASSERT_TRUE(blockPipeline.IsValid());
    PipelinePushConstantInfo blockInfo{};
    ASSERT_TRUE(dev->GetPipelinePushConstantInfo(blockPipeline, blockInfo));
    EXPECT_EQ(blockInfo.size, static_cast<uint32_t>(sizeof(PCCompute)));

    std::vector<uint8_t> noBlock;
    ASSERT_TRUE(Tests::ReadSpirvBytes("minimal_test.comp.spv", noBlock));
    PipelineDesc noBlockDesc{}; noBlockDesc.type = PipelineType::Compute; noBlockDesc.debugName = "NoBlockRecordedSize";
    noBlockDesc.computeShader = noBlock;
    DescriptorSetLayoutDesc setLayout{};
    DescriptorBinding output{};
    output.binding = 0; output.type = DescriptorType::StorageBuffer; output.count = 1;
    output.shaderStages = kShaderStageCompute;
    setLayout.bindings.push_back(output);
    noBlockDesc.descriptorSetLayouts.push_back(setLayout);
    PipelineHandle noBlockPipeline = dev->CreatePipeline(noBlockDesc);
    ASSERT_TRUE(noBlockPipeline.IsValid());
    PipelinePushConstantInfo noBlockInfo{};
    ASSERT_TRUE(dev->GetPipelinePushConstantInfo(noBlockPipeline, noBlockInfo));
    EXPECT_EQ(noBlockInfo.size, 0u);
}

