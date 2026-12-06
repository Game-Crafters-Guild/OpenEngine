#include <gtest/gtest.h>
#include <vector>
#include "Rendering/Core/Device.h"
#include "Rendering/Core/CommandList.h"
#include "TestUtils.h"

using namespace GameEngine::Rendering;

TEST(PushConstantsNamedRanges, ByNameAndById_Succeeds) {
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan; dd.enableDynamicRendering = true;
    auto dev = DeviceFactory::CreateDevice(dd);
    if (!dev || !dev->Initialize(dd)) { GTEST_SKIP() << "Device init failed"; }

    std::vector<uint8_t> vs, fs;
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.vert.spv", vs));
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.frag.spv", fs));

    PipelineDesc p{}; p.type = PipelineType::Graphics; p.debugName = "PC_NamedRanges_Gfx_Dedicated";
    p.vertexShader = vs; p.pixelShader = fs;
    p.colorAttachmentFormats = { (uint32_t)TextureFormat::RGBA8_UNORM };

    PipelineDesc::PushConstantRangeDesc r1; r1.name = "Transform"; r1.size = 64; r1.stagesMask = 0; r1.offset = 0;
    PipelineDesc::PushConstantRangeDesc r2; r2.name = "Params";    r2.size = 32; r2.stagesMask = 0; r2.offset = 0;
    p.pushConstantRanges = { r1, r2 };

    PipelineHandle ph = dev->CreatePipeline(p);
    ASSERT_TRUE(ph.IsValid());

    auto cl = dev->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(cl != nullptr);
    cl->Begin();
    cl->SetPipeline(ph);

    std::vector<uint8_t> transform(64, 0xAB);
    EXPECT_TRUE(cl->SetPushConstantsByName("Transform", transform.data(), transform.size(), 0));

    uint32_t paramsId = 0xFFFFFFFFu;
    ASSERT_TRUE(dev->FindPipelinePushConstantRangeId(ph, "Params", paramsId));
    struct ParamsSmall { uint32_t a, b, c, d; } params{};
    EXPECT_TRUE(cl->SetPushConstantsById(paramsId, params));

    cl->End();
}
