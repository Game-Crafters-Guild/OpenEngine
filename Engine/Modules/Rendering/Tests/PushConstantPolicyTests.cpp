#include <gtest/gtest.h>
#include "LogCapture.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Common/Utils.h"
#include "TestUtils.h"

#include <string>
#include <vector>

using namespace GameEngine::Rendering;

TEST(PushConstantPolicy, PipelineCreationFailsWhenOverLimit_Graphics) {
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.maxPushConstantBytes = 64; // tighten policy
    auto dev = DeviceFactory::CreateDevice(dd);
    ASSERT_TRUE(dev && dev->Initialize(dd));

    std::vector<uint8_t> vs = Utils::LoadShaderFile("triangle.vert.spv");
    std::vector<uint8_t> fs = Utils::LoadShaderFile("triangle.frag.spv");
    ASSERT_FALSE(vs.empty());
    ASSERT_FALSE(fs.empty());

    PipelineDesc pd{}; pd.type = PipelineType::Graphics;
    pd.vertexShader = vs; pd.pixelShader = fs;
    pd.colorAttachmentFormats = { (uint32_t)TextureFormat::RGBA8_UNORM };
    pd.pushConstantSize = 80; // exceed policy 64

    auto ph = dev->CreatePipeline(pd);
    EXPECT_FALSE(ph.IsValid());
}

// A compute pipeline past the push policy is refused with one error line that names the pipeline, the size, where
// the size came from, the policy and the fix.
TEST(PushConstantPolicy, PipelineCreationFailsWhenOverLimit_Compute) {
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.maxPushConstantBytes = 32;
    auto dev = DeviceFactory::CreateDevice(dd);
    ASSERT_TRUE(dev && dev->Initialize(dd));

    std::vector<uint8_t> cs = Utils::LoadShaderFile("minimal_test.comp.spv");
    ASSERT_FALSE(cs.empty());
    PipelineDesc pd{}; pd.type = PipelineType::Compute;
    pd.debugName = "PCPolicyDeclared";
    pd.computeShader = cs;
    pd.pushConstantSize = 64; // exceed policy 32

    std::vector<std::string> errors;
    bool created = true;
    {
        GameEngine::TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        created = dev->CreatePipeline(pd).IsValid();
    }
    EXPECT_FALSE(created);
    ASSERT_EQ(errors.size(), 1u) << "the refusal must write one error line";
    EXPECT_NE(errors[0].find("VulkanDevice: compute pipeline refused: pipeline 'PCPolicyDeclared' needs 64 bytes of "
                             "push constants (declared by PipelineDesc::pushConstantSize), past the push policy of 32 "
                             "bytes. Make the push constant block 32 bytes or less, move the data to a uniform buffer, "
                             "or raise DeviceDesc::maxPushConstantBytes."),
              std::string::npos)
        << errors[0];
}

// A compute desc that declares no push constants takes its shader's block. A block past the push policy is refused
// with one error line. pc_compute's block is 8 bytes; the policy is 4.
TEST(PushConstantPolicy, PipelineCreationFailsWhenShaderBlockOverLimit_Compute) {
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.maxPushConstantBytes = 4;
    auto dev = DeviceFactory::CreateDevice(dd);
    ASSERT_TRUE(dev && dev->Initialize(dd));

    std::vector<uint8_t> cs = Utils::LoadShaderFile("pc_compute.comp.spv");
    ASSERT_FALSE(cs.empty());
    PipelineDesc pd{}; pd.type = PipelineType::Compute;
    pd.debugName = "PCPolicyShaderBlock";
    pd.computeShader = cs;

    std::vector<std::string> errors;
    bool created = true;
    {
        GameEngine::TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        created = dev->CreatePipeline(pd).IsValid();
    }
    EXPECT_FALSE(created);
    ASSERT_EQ(errors.size(), 1u) << "the refusal must write one error line";
    EXPECT_NE(errors[0].find("VulkanDevice: compute pipeline refused: pipeline 'PCPolicyShaderBlock' needs 8 bytes of "
                             "push constants (the shader's push constant block; the desc declares no size), past the "
                             "push policy of 4 bytes. Make the push constant block 4 bytes or less, move the data to a "
                             "uniform buffer, or raise DeviceDesc::maxPushConstantBytes."),
              std::string::npos)
        << errors[0];
}
