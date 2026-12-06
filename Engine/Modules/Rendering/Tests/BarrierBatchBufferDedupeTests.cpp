#include <gtest/gtest.h>
#include "Rendering/Core/Device.h"
#include "Rendering/Core/CommandList.h"
#include "Vulkan/VulkanDevice/VulkanDevice.h"

using namespace GameEngine::Rendering;

static std::unique_ptr<IDevice> CreateDevice_Headless2(const char* appName) {
#ifdef _WIN32
    _putenv_s("GE_HEADLESS_TEST", "1");
#else
    setenv("GE_HEADLESS_TEST", "1", 1);
#endif
    DeviceDesc d{}; d.applicationName = appName; d.preferredAPI = GraphicsAPI::Vulkan; d.enableDynamicRendering = true;
    auto dev = DeviceFactory::CreateDevice(d);
    if (!dev || !dev->Initialize(d)) return nullptr;
    return dev;
}

TEST(BarrierBatchBufferDedupe, IdenticalBufferBarriersMergedInBatch)
{
    auto dev = CreateDevice_Headless2("BarrierBatchBufferDedupe");
    if (!dev) GTEST_SKIP() << "No Vulkan device available";
    auto* vk = dynamic_cast<VulkanDevice*>(dev.get());
    if (!vk) GTEST_SKIP() << "Not running on Vulkan backend";

    // Create a small buffer
    BufferDesc bd{}; bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::TransferSrc) | static_cast<uint32_t>(BufferUsage::TransferDst) | static_cast<uint32_t>(BufferUsage::Storage);
    BufferHandle buf = dev->CreateBuffer(bd);

    // Build two identical barriers for the same buffer
    ResourceBarrier b1 = ResourceBarrier::CreateBufferBarrier(buf, ResourceState::CopyDest, ResourceState::CopySource);
    ResourceBarrier b2 = ResourceBarrier::CreateBufferBarrier(buf, ResourceState::CopyDest, ResourceState::CopySource);

    std::unique_ptr<CommandList> cl = dev->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(cl != nullptr);
    cl->Begin();
    std::vector<ResourceBarrier> batch{ b1, b2 };
    cl->BarrierBatch(batch);
    cl->End();

    vk->ClearDebugBarriers();
    dev->ExecuteCommandLists(std::vector<CommandList*>{ cl.get() });

    // Single vkCmdPipelineBarrier2 call, and only 1 buffer barrier in that batch
    EXPECT_EQ(vk->GetDebugPipelineBarrier2Calls(), 1u);
    EXPECT_EQ(vk->GetDebugLastDependencyBufferCount(), 1u);
    EXPECT_EQ(vk->GetDebugLastDependencyImageCount(), 0u);
    // Memory barriers not involved here
    EXPECT_EQ(vk->GetDebugLastDependencyMemoryCount(), 0u);

    dev->DestroyBuffer(buf);
}

TEST(BarrierBatchBufferDedupe, IdenticalImageBarriersMergedInBatch)
{
    auto dev = CreateDevice_Headless2("BarrierBatchImageMerge");
    if (!dev) GTEST_SKIP() << "No Vulkan device available";
    auto* vk = dynamic_cast<VulkanDevice*>(dev.get());
    if (!vk) GTEST_SKIP() << "Not running on Vulkan backend";

    TextureDesc td{};
    td.width = 4;
    td.height = 4;
    td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    td.debugName = "BarrierBatchImageMerge";
    TextureHandle tex = dev->CreateTexture(td);
    ASSERT_TRUE(tex.IsValid());

    // A graph-owned barrier takes its old layout from the barrier, so the two copies are identical.
    ResourceBarrier barrier = ResourceBarrier::CreateTextureBarrier(tex, ResourceState::Undefined, ResourceState::CopyDest);
    barrier.rgAuthoritativeLayout = true;

    std::unique_ptr<CommandList> cl = dev->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(cl != nullptr);
    cl->Begin();
    std::vector<ResourceBarrier> batch{ barrier, barrier };
    cl->BarrierBatch(batch);
    cl->End();

    // The batch's one dependency holds one image barrier
    EXPECT_EQ(vk->GetDebugLastDependencyImageCount(), 1u);
    EXPECT_EQ(vk->GetDebugLastDependencyBufferCount(), 0u);
    EXPECT_EQ(vk->GetDebugLastDependencyMemoryCount(), 0u);

    dev->WaitForIdle();
    dev->DestroyTexture(tex);
}

// More copies of each kind than the batch's stack arrays hold, so the batch translates into the thread's scratch.
TEST(BarrierBatchBufferDedupe, IdenticalBarriersOfALargeBatchMergeToOnePerKind)
{
    auto dev = CreateDevice_Headless2("BarrierBatchLargeMerge");
    if (!dev) GTEST_SKIP() << "No Vulkan device available";
    auto* vk = dynamic_cast<VulkanDevice*>(dev.get());
    if (!vk) GTEST_SKIP() << "Not running on Vulkan backend";

    BufferDesc bd{}; bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::TransferSrc) | static_cast<uint32_t>(BufferUsage::TransferDst);
    BufferHandle buf = dev->CreateBuffer(bd);
    ASSERT_TRUE(buf.IsValid());
    TextureDesc td{};
    td.width = 4;
    td.height = 4;
    td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    td.debugName = "BarrierBatchLargeMerge";
    TextureHandle tex = dev->CreateTexture(td);
    ASSERT_TRUE(tex.IsValid());

    ResourceBarrier image = ResourceBarrier::CreateTextureBarrier(tex, ResourceState::Undefined, ResourceState::CopyDest);
    image.rgAuthoritativeLayout = true;
    const ResourceBarrier buffer = ResourceBarrier::CreateBufferBarrier(buf, ResourceState::CopyDest, ResourceState::CopySource);
    const ResourceBarrier memory = ResourceBarrier::CreateMemoryBarrier(
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    constexpr std::size_t kCopiesPerKind = 64;
    std::vector<ResourceBarrier> batch;
    batch.insert(batch.end(), kCopiesPerKind, image);
    batch.insert(batch.end(), kCopiesPerKind, buffer);
    batch.insert(batch.end(), kCopiesPerKind, memory);

    std::unique_ptr<CommandList> cl = dev->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(cl != nullptr);
    cl->Begin();
    cl->BarrierBatch(batch);
    cl->End();

    EXPECT_EQ(vk->GetDebugLastDependencyImageCount(), 1u);
    EXPECT_EQ(vk->GetDebugLastDependencyBufferCount(), 1u);
    EXPECT_EQ(vk->GetDebugLastDependencyMemoryCount(), 1u);

    dev->WaitForIdle();
    dev->DestroyTexture(tex);
    dev->DestroyBuffer(buf);
}

