#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFullscreen.h"
#include "Tests/TestUtils.h"

#include <gtest/gtest.h>

#include <string>

using namespace GameEngine::Rendering;

namespace
{
constexpr const char* kPipelineName = "Test.Copy";
constexpr const char* kLayoutName = "Test.Copy.Set0";
} // namespace

// AddCopyPass binds one combined-image-sampler at set 0 binding 0; the loaded
// desc must carry exactly that layout on canonical fullscreen state. The suite's
// build writes the package, so a package that does not resolve is a failure.
TEST(RGCopyPipeline, LoadsStockCopyOnFullscreenState)
{
    DescriptorSetLayoutDesc layout{};
    PipelineDesc pipeline{};
    ASSERT_TRUE(RenderGraph::LoadCopyPipelineDesc(ShaderSourceKind::SpirV, kPipelineName, kLayoutName,
                                                  layout, pipeline))
        << "Shaders/copy.shaderpkg does not resolve under "
        << GameEngine::TestPaths::StagedRoot().generic_string();

    ASSERT_EQ(layout.bindings.size(), 1u);
    EXPECT_EQ(layout.bindings[0].binding, 0u);
    EXPECT_EQ(layout.bindings[0].type, DescriptorType::CombinedImageSampler);
    EXPECT_EQ(layout.bindings[0].shaderStages, kShaderStageFragment);
    EXPECT_STREQ(layout.debugName, kLayoutName);

    EXPECT_FALSE(pipeline.vertexShader.empty());
    EXPECT_FALSE(pipeline.pixelShader.empty());
    EXPECT_EQ(pipeline.type, PipelineType::Graphics);
    EXPECT_EQ(pipeline.rasterizationSamples, 1u);
    EXPECT_STREQ(pipeline.debugName, kPipelineName);
    ASSERT_EQ(pipeline.descriptorSetLayouts.size(), 1u);
    EXPECT_EQ(pipeline.descriptorSetLayouts[0].bindings.size(), 1u);
}

// A package that is not staged returns false with the loader's reason, and leaves the outputs untouched.
TEST(RGFullscreenPipeline, AMissingPackageReturnsItsReason)
{
    const DescriptorBinding source{0, DescriptorType::CombinedImageSampler, 1, kShaderStageFragment};
    DescriptorSetLayoutDesc layout{};
    PipelineDesc pipeline{};
    std::string error;
    EXPECT_FALSE(RenderGraph::LoadFullscreenPipelineDesc("Shaders/no_such_package.shaderpkg", ShaderSourceKind::SpirV,
                                                         kPipelineName, kLayoutName, {&source, 1}, layout, pipeline,
                                                         &error));
    EXPECT_FALSE(error.empty()) << "the caller's warning has no reason to print";
    EXPECT_TRUE(layout.bindings.empty());
    EXPECT_TRUE(pipeline.vertexShader.empty());
}
