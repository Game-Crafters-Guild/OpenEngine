/**
 * @file VulkanRenderPassClearTests.cpp
 * @brief Clear values of a Vulkan render pass without dynamic rendering when it has resolve attachments.
 */

#include <gtest/gtest.h>

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Types/Color.h"

#include <cstdint>
#include <memory>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{

constexpr uint32_t kTargetSize = 4;
constexpr uint32_t kSampleCount = 4;

TextureHandle CreateTarget(IDevice& device, TextureFormat format, uint32_t sampleCount, TextureUsage usage)
{
    TextureDesc desc{};
    desc.width = kTargetSize;
    desc.height = kTargetSize;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(usage);
    desc.sampleCount = sampleCount;
    return device.CreateTexture(desc);
}

BufferHandle CreateReadback(IDevice& device)
{
    BufferDesc desc{};
    desc.size = static_cast<size_t>(kTargetSize) * kTargetSize * 4;
    desc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
    desc.memoryUsage = BufferMemoryUsage::Readback;
    return device.CreateBuffer(desc);
}

// Gives the first RGBA8 pixel of a read-back buffer.
std::vector<uint8_t> FirstTexel(IDevice& device, BufferHandle buffer)
{
    const auto* mapped = static_cast<const uint8_t*>(device.MapBuffer(buffer));
    if (mapped == nullptr)
    {
        return {};
    }
    std::vector<uint8_t> texel(mapped, mapped + 4);
    device.UnmapBuffer(buffer);
    return texel;
}

} // namespace

// Attachments are listed color 0, its resolve, color 1, its resolve, depth.
// Each one must get its own clear value, not the value at its place in a list of colors then depth.
TEST(VulkanRenderPassClear, EachAttachmentGetsItsOwnClearValueWhenColorsHaveResolves)
{
    DeviceDesc deviceDesc{};
    deviceDesc.preferredAPI = GraphicsAPI::Vulkan;
    deviceDesc.enableSwapchain = false;
    deviceDesc.enableDynamicRendering = false;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(deviceDesc);
    if (!device || !device->Initialize(deviceDesc))
    {
        GTEST_SKIP() << "no Vulkan device";
    }
    if (device->GetAPI() != GraphicsAPI::Vulkan)
    {
        device->Shutdown();
        GTEST_SKIP() << "the device is not Vulkan";
    }

    const TextureUsage resolveUsage = TextureUsage::RenderTarget | TextureUsage::TransferSrc;
    const TextureHandle color0 = CreateTarget(*device, TextureFormat::RGBA8_UNORM, kSampleCount, TextureUsage::RenderTarget);
    const TextureHandle color1 = CreateTarget(*device, TextureFormat::RGBA8_UNORM, kSampleCount, TextureUsage::RenderTarget);
    const TextureHandle resolve0 = CreateTarget(*device, TextureFormat::RGBA8_UNORM, 1, resolveUsage);
    const TextureHandle resolve1 = CreateTarget(*device, TextureFormat::RGBA8_UNORM, 1, resolveUsage);
    const TextureHandle depth = CreateTarget(*device, TextureFormat::D32_FLOAT, kSampleCount, TextureUsage::DepthStencil);
    const BufferHandle readback0 = CreateReadback(*device);
    const BufferHandle readback1 = CreateReadback(*device);
    ASSERT_TRUE(color0.IsValid() && color1.IsValid() && resolve0.IsValid() && resolve1.IsValid() && depth.IsValid() &&
                readback0.IsValid() && readback1.IsValid());

    {
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        RenderPassDesc pass{};
        pass.colorTargetCount = 2;
        pass.colorTargets[0] = color0;
        pass.colorTargets[1] = color1;
        pass.resolveColorTargets[0] = resolve0;
        pass.resolveColorTargets[1] = resolve1;
        for (uint32_t slot = 0; slot < 2; ++slot)
        {
            pass.clearColor[slot] = true;
            pass.colorStoreOp[slot] = RenderPassDesc::StoreOp::Store;
        }
        pass.clearColorValue[0] = GameEngine::ColorLinear(1.0f, 0.0f, 0.0f, 1.0f);
        pass.clearColorValue[1] = GameEngine::ColorLinear(0.0f, 1.0f, 0.0f, 1.0f);
        pass.depthTarget = depth;
        pass.clearDepth = true;
        pass.clearDepthValue = 0.5f;
        pass.depthStoreOp = RenderPassDesc::StoreOp::Store;
        cl->BeginRenderPass(pass);
        cl->EndRenderPass();
        cl->CopyTextureToBuffer(resolve0, readback0, kTargetSize, kTargetSize);
        cl->CopyTextureToBuffer(resolve1, readback1, kTargetSize, kTargetSize);
        cl->End();
        device->ExecuteCommandLists({cl.get()});
        device->WaitForIdle();
    }

    EXPECT_EQ(FirstTexel(*device, readback0), (std::vector<uint8_t>{255, 0, 0, 255}));
    EXPECT_EQ(FirstTexel(*device, readback1), (std::vector<uint8_t>{0, 255, 0, 255}));

    device->DestroyBuffer(readback1);
    device->DestroyBuffer(readback0);
    for (const TextureHandle texture : {depth, resolve1, resolve0, color1, color0})
    {
        device->DestroyTexture(texture);
    }
    device->Shutdown();
}
