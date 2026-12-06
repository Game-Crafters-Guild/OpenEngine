#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/ViewParamsLayout.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{
using Texels = std::vector<float>; // RGBA, row by row

// The screen sizes, in pixels. At an odd size the last column and row are the first pixel of a 2x2 quad whose second
// pixel is a helper lane past the screen's edge.
constexpr uint32_t kEvenSize = 8;
constexpr uint32_t kOddSize = 7;

// The test scene, in meters of eye depth. The scene and the water are planes, so the gap changes by the same amount
// per pixel everywhere: kGapPerPixelX along x and kGapPerPixelY along y.
constexpr float kSceneEye = 50.0f;
constexpr float kScenePerPixelX = 2.0f;
constexpr float kScenePerPixelY = 0.5f;
constexpr float kWaterEye = 40.0f;
constexpr float kWaterPerPixelX = 0.25f;
constexpr float kWaterPerPixelY = -0.125f;
constexpr float kGapPerPixelX = kScenePerPixelX - kWaterPerPixelX;
constexpr float kGapPerPixelY = kScenePerPixelY - kWaterPerPixelY;
// A silhouette: from column kStepColumn and from row kStepRow the scene lies further behind. Each step is between the
// two pixels of a 2x2 quad, so the quad's own difference holds it on that side.
constexpr uint32_t kStepColumn = 5;
constexpr uint32_t kStepRow = 3;
constexpr float kStepX = 100.0f;
constexpr float kStepY = 80.0f;
constexpr float kTolerance = 1.0e-3f;

std::vector<uint8_t> LoadStagedShader(const std::string& filename)
{
    return Utils::ReadFile((GameEngine::TestPaths::StagedRoot() / "Shaders" / filename).string());
}

// Draws water_intersection_gap_probe.frag over a test scene and reads back each pixel's result.
class WaterIntersectionGapShaderTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Sampler = m_Device->CreateSampler(SamplerDesc::PointClamp("WaterIntersectionGapShaderTest"));
        ASSERT_TRUE(m_Sampler.IsValid());
        ASSERT_TRUE(CreatePipeline());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (const auto texture : m_Textures)
            m_Device->DestroyTexture(texture);
        for (const auto buffer : m_Buffers)
            m_Device->DestroyBuffer(buffer);
        if (m_Pipeline.IsValid())
            m_Device->DestroyPipeline(m_Pipeline);
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        m_Device->Shutdown();
    }

    bool CreatePipeline()
    {
        const auto vertex = LoadStagedShader("fullscreen_noinput.vert.spv");
        const auto fragment = LoadStagedShader("water_intersection_gap_probe.frag.spv");
        EXPECT_FALSE(vertex.empty());
        EXPECT_FALSE(fragment.empty());
        if (vertex.empty() || fragment.empty())
            return false;
        StageReflectionResult vertexReflection{}, fragmentReflection{};
        const ReflectionOptions options{};
        EXPECT_TRUE(ReflectSpirv(ShaderStageKind::Vertex, reinterpret_cast<const uint32_t*>(vertex.data()),
                                 vertex.size() / 4, options, vertexReflection, nullptr));
        EXPECT_TRUE(ReflectSpirv(ShaderStageKind::Fragment, reinterpret_cast<const uint32_t*>(fragment.data()),
                                 fragment.size() / 4, options, fragmentReflection, nullptr));
        m_Meta = MergeStages({vertexReflection, fragmentReflection});
        EXPECT_EQ(m_Meta.Sets.size(), 1u);
        if (m_Meta.Sets.size() != 1u)
            return false;
        m_Desc.type = PipelineType::Graphics;
        m_Desc.vertexShader = vertex;
        m_Desc.pixelShader = fragment;
        MaterialBuilder::FormatsHint formats{};
        formats.ColorFormats = {static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT)};
        std::string why;
        EXPECT_TRUE(MaterialBuilder::BuildPipelineDescFromMeta(m_Meta, m_Desc, formats, MaterialBuilder::MergeMode::Auto,
                                                               MaterialBuilder::PushConstantPolicy{}, &why))
            << why;
        m_Desc.rasterizationState.cullMode = CullModeFlagBits::None;
        m_Pipeline = m_Device->CreatePipeline(m_Desc);
        EXPECT_TRUE(m_Pipeline.IsValid());
        return m_Pipeline.IsValid();
    }

    TextureHandle CreateImage(uint32_t width, uint32_t height, const Texels* texels)
    {
        TextureDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.depth = 1;
        desc.mipLevels = desc.arrayLayers = desc.sampleCount = 1;
        desc.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget |
                                           TextureUsage::TransferSrc | TextureUsage::TransferDst);
        desc.debugName = "WaterIntersectionGapShaderTest.Image";
        const auto texture = m_Device->CreateTexture(desc);
        EXPECT_TRUE(texture.IsValid());
        m_Textures.push_back(texture);
        if (!texels || !texture.IsValid())
            return texture;
        const size_t bytes = texels->size() * sizeof(float);
        const auto upload = m_Device->CreateUploadBuffer(bytes, "WaterIntersectionGapShaderTest.Upload");
        m_Buffers.push_back(upload);
        m_Device->UpdateBuffer(upload, 0, bytes, texels->data());
        auto command = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        command->Begin();
        command->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::Undefined, ResourceState::CopyDest));
        const size_t rowBytes = width * 4 * sizeof(float);
        command->CopyBufferToTextureSubresource(upload, texture, 0, 0, width, height, 0, rowBytes);
        command->Barrier(
            ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopyDest, ResourceState::ShaderResource));
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();
        return texture;
    }

    // The view with an identity inverse projection, so a raw depth reads back as the same eye depth.
    BufferHandle CreateViewParams(uint32_t width, uint32_t height)
    {
        ViewParamsUBO view{};
        for (int i = 0; i < 4; ++i)
            view.ge_invProj[i * 5] = 1.0f;
        view.ge_screenSize[0] = static_cast<float>(width);
        view.ge_screenSize[1] = static_cast<float>(height);
        view.ge_screenSize[2] = 1.0f / static_cast<float>(width);
        view.ge_screenSize[3] = 1.0f / static_cast<float>(height);
        BufferDesc desc{};
        desc.size = sizeof(view);
        desc.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        const auto buffer = m_Device->CreateBuffer(desc);
        EXPECT_TRUE(buffer.IsValid());
        m_Buffers.push_back(buffer);
        m_Device->UpdateBuffer(buffer, 0, sizeof(view), &view);
        return buffer;
    }

    // Draws the probe over a width by height screen and reads back the result. The scene's eye depth covers the screen
    // and the water's eye depth one texel more on each axis (red channels).
    Texels Draw(uint32_t width, uint32_t height, const Texels& sceneEye, const Texels& waterEye)
    {
        const auto scene = CreateImage(width, height, &sceneEye);
        const auto water = CreateImage(width + 1, height + 1, &waterEye);
        const auto target = CreateImage(width, height, nullptr);
        const auto view = CreateViewParams(width, height);
        DescriptorSetDesc setDesc{};
        setDesc.layout = m_Desc.descriptorSetLayouts[0];
        setDesc.transient = false;
        const auto set = m_Device->CreateDescriptorSet(setDesc);
        EXPECT_TRUE(set.IsValid());
        for (const auto& binding : m_Meta.Sets[0].Bindings)
        {
            if (binding.Name == "ge_sceneDepth")
                m_Device->UpdateCombinedImageSamplerBinding(set, binding.Binding, scene, m_Sampler);
            else if (binding.Name == "uWaterEye")
                m_Device->UpdateCombinedImageSamplerBinding(set, binding.Binding, water, m_Sampler);
            else if (binding.Name.find("ViewParams") != std::string::npos)
                m_Device->UpdateBufferBinding(set, binding.Binding, view, 0, sizeof(ViewParamsUBO));
            else
                ADD_FAILURE() << "unexpected binding " << binding.Name;
        }

        const size_t bytes = static_cast<size_t>(width) * height * 4 * sizeof(float);
        const auto readback = m_Device->CreateReadbackBuffer(bytes, "WaterIntersectionGapShaderTest.Readback");
        m_Buffers.push_back(readback);
        auto command = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        command->Begin();
        command->Barrier(
            ResourceBarrier::CreateTextureBarrier(target, ResourceState::Undefined, ResourceState::RenderTarget));
        RenderPassDesc pass{};
        pass.colorTargets[0] = target;
        pass.colorTargetCount = 1;
        pass.clearColor[0] = true;
        pass.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
        command->BeginRenderPass(pass);
        command->SetViewport(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height));
        command->SetScissor(0, 0, static_cast<int>(width), static_cast<int>(height));
        command->SetPipeline(m_Pipeline);
        command->BindDescriptorSet(0, set, m_Pipeline);
        command->Draw(3, 1);
        command->EndRenderPass();
        command->Barrier(
            ResourceBarrier::CreateTextureBarrier(target, ResourceState::RenderTarget, ResourceState::CopySource));
        command->CopyTextureToBuffer(target, readback, width, height, 0, 0, 0, 0);
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyDescriptorSet(set);

        Texels result(static_cast<size_t>(width) * height * 4, -17.0f);
        const void* mapped = m_Device->MapBuffer(readback);
        EXPECT_NE(mapped, nullptr);
        if (mapped)
            std::memcpy(result.data(), mapped, bytes);
        m_Device->UnmapBuffer(readback);
        return result;
    }

    // The probe over the test scene on a size by size screen: two planes, with the scene's steps at kStepColumn and
    // kStepRow.
    Texels DrawSilhouetteScene(uint32_t size)
    {
        Texels scene(static_cast<size_t>(size) * size * 4, 0.0f);
        Texels water(static_cast<size_t>(size + 1) * (size + 1) * 4, 0.0f);
        for (uint32_t y = 0; y <= size; ++y)
        {
            for (uint32_t x = 0; x <= size; ++x)
            {
                const float waterEye = kWaterEye + kWaterPerPixelX * x + kWaterPerPixelY * y;
                water[(static_cast<size_t>(y) * (size + 1) + x) * 4] = waterEye;
                if (x == size || y == size)
                    continue;
                scene[(static_cast<size_t>(y) * size + x) * 4] = kSceneEye + kScenePerPixelX * x + kScenePerPixelY * y +
                                                                 (x >= kStepColumn ? kStepX : 0.0f) +
                                                                 (y >= kStepRow ? kStepY : 0.0f);
            }
        }
        return Draw(size, size, scene, water);
    }

    std::unique_ptr<IDevice> m_Device;
    SamplerHandle m_Sampler{};
    ShaderMeta m_Meta{};
    PipelineDesc m_Desc{};
    PipelineHandle m_Pipeline{};
    std::vector<TextureHandle> m_Textures;
    std::vector<BufferHandle> m_Buffers;
};

bool OnScreenEdge(uint32_t x, uint32_t y, uint32_t size)
{
    return x == 0 || y == 0 || x == size - 1 || y == size - 1;
}
} // namespace

// Inside the screen every pixel reads the scene's slope, also the two pixels of a quad that holds the step at a
// silhouette: there the difference to the neighbor outside the quad is the slope, and the quad's own is the step.
TEST_F(WaterIntersectionGapShaderTest, AStepInsideAQuadDoesNotCountAsTheGapsChange)
{
    const Texels result = DrawSilhouetteScene(kEvenSize);
    for (uint32_t y = 0; y < kEvenSize; ++y)
    {
        for (uint32_t x = 0; x < kEvenSize; ++x)
        {
            if (OnScreenEdge(x, y, kEvenSize))
                continue;
            SCOPED_TRACE(::testing::Message() << "pixel (" << x << ", " << y << ")");
            const size_t index = (static_cast<size_t>(y) * kEvenSize + x) * 4;
            EXPECT_NEAR(result[index + 0], kGapPerPixelX, kTolerance);
            EXPECT_NEAR(result[index + 1], kGapPerPixelY, kTolerance);
        }
    }
    EXPECT_NEAR(result[2], kSceneEye - kWaterEye, kTolerance);
}

// In the first and last column and row one neighbor is off the screen: the neighbor outside the quad, or at an odd size
// the quad's other pixel. The pixel reads the scene's slope from the neighbor on the screen, and the line does not
// light a border pixel at full strength.
TEST_F(WaterIntersectionGapShaderTest, AtTheScreenEdgeThePixelKeepsTheScenesSlope)
{
    for (const uint32_t size : {kEvenSize, kOddSize})
    {
        const Texels result = DrawSilhouetteScene(size);
        for (uint32_t y = 0; y < size; ++y)
        {
            for (uint32_t x = 0; x < size; ++x)
            {
                if (!OnScreenEdge(x, y, size))
                    continue;
                SCOPED_TRACE(::testing::Message() << size << " by " << size << " screen, pixel (" << x << ", " << y
                                                  << ")");
                const size_t index = (static_cast<size_t>(y) * size + x) * 4;
                EXPECT_NEAR(result[index + 0], kGapPerPixelX, kTolerance);
                EXPECT_NEAR(result[index + 1], kGapPerPixelY, kTolerance);
            }
        }
    }
}
