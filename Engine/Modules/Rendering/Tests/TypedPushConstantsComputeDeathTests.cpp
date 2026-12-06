#include "LogCapture.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "ScopedEnvVar.h"
#include "TestUtils.h"

#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine::Rendering;

struct PushConstants144 { unsigned char Bytes[144]; };

// A push constant write past the limit of a compute pipeline is refused. Where asserts are compiled in, the assert
// stops the process. Where they are not, the call writes one error line and returns, and the write does not reach
// the driver.
TEST(TypedPushConstantsDeath, Compute_ExceedsEffectiveLimit) {
    Tests::ScopedEnvVar validationAssert("GE_VK_VALIDATION_ASSERT", "0");
    DeviceDesc deviceDesc{};
    deviceDesc.preferredAPI = GraphicsAPI::Vulkan;
    deviceDesc.enableDynamicRendering = true;
    deviceDesc.enableDebugLayer = true;
    auto device = DeviceFactory::CreateDevice(deviceDesc);
    ASSERT_TRUE(device && device->Initialize(deviceDesc));

    std::vector<uint8_t> computeShader;
    ASSERT_TRUE(Tests::ReadSpirvBytes("pc_compute.comp.spv", computeShader));

    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Compute;
    pipelineDesc.debugName = "PCDeathCompute";
    pipelineDesc.computeShader = computeShader;

    PipelineHandle pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(pipeline.IsValid());

    auto commandList = device->CreateCommandList(IDevice::QueueType::Compute);
    ASSERT_TRUE(commandList != nullptr);
    commandList->Begin();
    commandList->SetPipeline(pipeline);

#if defined(NDEBUG)
    PushConstants144 big{};
    std::vector<std::string> errors;
    device->ResetValidationStats();
    {
        GameEngine::TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        commandList->SetPushConstants(big);
    }
    // The pipeline layout holds only the shader's 8-byte range, so the validation layer reports a write that reaches
    // vkCmdPushConstants. Where the layer is not installed, Enabled is false.
    if (device->GetValidationStats().Enabled)
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u) << "the refused write reached vkCmdPushConstants";
    ASSERT_EQ(errors.size(), 1u) << "the refused write must write one error line";
    // The description declares no push constants, so the compute pipeline allows the shader's 8-byte block.
    EXPECT_NE(errors[0].find("VulkanCommandList: push constant write refused: 144 bytes at offset 0 end past the 8 "
                             "bytes that pipeline 'PCDeathCompute' allows for push constants."),
              std::string::npos)
        << errors[0];
#elif GTEST_HAS_DEATH_TEST
    PushConstants144 big{};
    ASSERT_DEATH({ commandList->SetPushConstants(big); }, "Push constants");
#else
    GTEST_SKIP() << "Death tests not supported";
#endif
    commandList->End();
}

struct PushConstants8 { unsigned char Bytes[8]; };

// A push onto a compute pipeline whose shader declares no push-constant block is a caller's error: its layout holds no
// push constant range. Where asserts are compiled in, the assert stops the process. Where they are not, the call writes
// one error line and returns, and the write does not reach the driver.
TEST(TypedPushConstantsDeath, Compute_PushOntoShaderWithNoBlock) {
    Tests::ScopedEnvVar validationAssert("GE_VK_VALIDATION_ASSERT", "0");
    DeviceDesc deviceDesc{};
    deviceDesc.preferredAPI = GraphicsAPI::Vulkan;
    deviceDesc.enableDynamicRendering = true;
    deviceDesc.enableDebugLayer = true;
    auto device = DeviceFactory::CreateDevice(deviceDesc);
    ASSERT_TRUE(device && device->Initialize(deviceDesc));

    std::vector<uint8_t> computeShader;
    ASSERT_TRUE(Tests::ReadSpirvBytes("minimal_test.comp.spv", computeShader));

    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Compute;
    pipelineDesc.debugName = "PCNoBlockCompute";
    pipelineDesc.computeShader = computeShader;
    DescriptorSetLayoutDesc setLayout{};
    DescriptorBinding output{};
    output.binding = 0;
    output.type = DescriptorType::StorageBuffer;
    output.count = 1;
    output.shaderStages = kShaderStageCompute;
    setLayout.bindings.push_back(output);
    pipelineDesc.descriptorSetLayouts.push_back(setLayout);

    PipelineHandle pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(pipeline.IsValid());

    auto commandList = device->CreateCommandList(IDevice::QueueType::Compute);
    ASSERT_TRUE(commandList != nullptr);
    commandList->Begin();
    commandList->SetPipeline(pipeline);

    PushConstants8 small{};
#if defined(NDEBUG)
    std::vector<std::string> errors;
    device->ResetValidationStats();
    {
        GameEngine::TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        commandList->SetPushConstants(small);
    }
    if (device->GetValidationStats().Enabled)
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u) << "the refused write reached vkCmdPushConstants";
    ASSERT_EQ(errors.size(), 1u) << "the refused write must write one error line";
    EXPECT_NE(errors[0].find("VulkanCommandList: push constant write refused: pipeline 'PCNoBlockCompute' has no "
                             "push constant range for 8 bytes at offset 0: its layout holds none."),
              std::string::npos)
        << errors[0];
#elif GTEST_HAS_DEATH_TEST
    ASSERT_DEATH({ commandList->SetPushConstants(small); }, "no push constant range");
#else
    GTEST_SKIP() << "Death tests not supported";
#endif
    commandList->End();
}

