#include "LogCapture.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "TestUtils.h"

#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine::Rendering;

struct PushConstants32 { unsigned char Bytes[32]; };
struct PushConstants96 { unsigned char Bytes[96]; };

// A push constant write that ends past the limit at an offset is refused. Where asserts are compiled in, the assert
// stops the process. Where they are not, the call writes one error line and returns.
TEST(TypedPushConstantsDeath, Offset_ExceedsRange) {
    DeviceDesc deviceDesc{};
    deviceDesc.preferredAPI = GraphicsAPI::Vulkan;
    deviceDesc.enableDynamicRendering = true;
    auto device = DeviceFactory::CreateDevice(deviceDesc);
    ASSERT_TRUE(device && device->Initialize(deviceDesc));

    std::vector<uint8_t> vertexShader, fragmentShader;
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.vert.spv", vertexShader));
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.frag.spv", fragmentShader));

    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Graphics;
    pipelineDesc.debugName = "PCOffsetDeath";
    pipelineDesc.vertexShader = vertexShader;
    pipelineDesc.pixelShader = fragmentShader;
    pipelineDesc.colorAttachmentFormats = { (uint32_t)TextureFormat::RGBA8_UNORM };

    PipelineHandle pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(pipeline.IsValid());

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(commandList != nullptr);
    commandList->Begin();
    commandList->SetPipeline(pipeline);

#if defined(NDEBUG)
    PushConstants96 big{};
    std::vector<std::string> errors;
    {
        GameEngine::TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        // The 96 bytes fit the 128-byte policy budget, but at offset 64 they end at byte 160.
        commandList->SetConstants(0, /*offset*/64, sizeof(big), &big);
    }
    ASSERT_EQ(errors.size(), 1u) << "the refused write must write one error line";
    EXPECT_NE(errors[0].find("VulkanCommandList: push constant write refused: 96 bytes at offset 64 end past the 128 "
                             "bytes that pipeline 'PCOffsetDeath' allows for push constants."),
              std::string::npos)
        << errors[0];
#elif GTEST_HAS_DEATH_TEST
    PushConstants96 big{};
    // Offset + size = 160 > 128 (should assert)
    ASSERT_DEATH({ commandList->SetConstants(0, /*offset*/64, sizeof(big), &big); }, "exceed");
#else
    GTEST_SKIP() << "Death tests not supported";
#endif
    commandList->End();
}

TEST(TypedPushConstants, Offset_WithinRange) {
    DeviceDesc deviceDesc{};
    deviceDesc.preferredAPI = GraphicsAPI::Vulkan;
    deviceDesc.enableDynamicRendering = true;
    auto device = DeviceFactory::CreateDevice(deviceDesc);
    if (!device || !device->Initialize(deviceDesc)) {
        GTEST_SKIP() << "Device init failed";
    }

    std::vector<uint8_t> vertexShader, fragmentShader;
    if (!Tests::ReadSpirvBytes("triangle.vert.spv", vertexShader) || !Tests::ReadSpirvBytes("triangle.frag.spv", fragmentShader)) {
        GTEST_SKIP() << "Missing triangle shaders";
    }

    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Graphics;
    pipelineDesc.debugName = "PCOffsetWithin";
    pipelineDesc.vertexShader = vertexShader;
    pipelineDesc.pixelShader = fragmentShader;
    pipelineDesc.colorAttachmentFormats = { (uint32_t)TextureFormat::RGBA8_UNORM };

    PipelineHandle pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(pipeline.IsValid());

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(commandList != nullptr);
    commandList->Begin();
    commandList->SetPipeline(pipeline);

    PushConstants32 lowBlock{};
    PushConstants96 highBlock{};
    commandList->SetConstants(0, /*offset*/0, sizeof(lowBlock), &lowBlock);
    commandList->SetConstants(0, /*offset*/32, sizeof(highBlock), &highBlock); // 32 + 96 = 128 OK
    commandList->End();

    SUCCEED();
}

