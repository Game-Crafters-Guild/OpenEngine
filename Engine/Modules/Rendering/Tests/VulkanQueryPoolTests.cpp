// Per-queue-family timestampValidBits gating and wrap-safe tick subtraction for VulkanQueryPool.

#include "Source/Vulkan/VulkanQueryPool.h"

#include "Rendering/Core/Device.h"
#include "Source/Vulkan/VulkanCommandList.h"
#include "Source/Vulkan/VulkanDevice/VulkanDevice.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{

VkQueueFamilyProperties MakeQueueFamily(VkQueueFlags flags, uint32_t timestampValidBits)
{
    VkQueueFamilyProperties properties{};
    properties.queueFlags = flags;
    properties.queueCount = 1;
    properties.timestampValidBits = timestampValidBits;
    properties.minImageTransferGranularity = {1, 1, 1};
    return properties;
}

std::unique_ptr<IDevice> CreateHeadlessVulkanDevice()
{
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableDynamicRendering = true;
    desc.enableSwapchain = false;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        return nullptr;
    return device;
}

} // namespace

TEST(VulkanQueryPoolTimestampSupport, CapturesValidBitsPerQueueFamily)
{
    const std::vector<VkQueueFamilyProperties> families = {
        MakeQueueFamily(VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, 36),
        MakeQueueFamily(VK_QUEUE_TRANSFER_BIT, 0),
        MakeQueueFamily(VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, 48),
    };

    const VulkanQueryPool::TimestampSupport support =
        VulkanQueryPool::TimestampSupport::FromQueueFamilies(families, 1.0);

    EXPECT_TRUE(support.AnyFamilySupported());
    EXPECT_TRUE(support.SupportsQueueFamily(0));
    EXPECT_EQ(support.ValidBitsForQueueFamily(0), 36u);
    EXPECT_FALSE(support.SupportsQueueFamily(1));
    EXPECT_EQ(support.ValidBitsForQueueFamily(1), 0u);
    EXPECT_TRUE(support.SupportsQueueFamily(2));
    EXPECT_EQ(support.ValidBitsForQueueFamily(2), 48u);
    EXPECT_FALSE(support.SupportsQueueFamily(3));
    EXPECT_EQ(support.ValidBitsForQueueFamily(3), 0u);
    EXPECT_FALSE(support.SupportsQueueFamily(VK_QUEUE_FAMILY_IGNORED));
    EXPECT_EQ(support.ValidBitsForQueueFamily(VK_QUEUE_FAMILY_IGNORED), 0u);
}

TEST(VulkanQueryPoolTimestampSupport, DisablesAllFamiliesWhenPeriodNonPositiveOrAllZeroBits)
{
    const std::vector<VkQueueFamilyProperties> zeroBitFamilies = {
        MakeQueueFamily(VK_QUEUE_GRAPHICS_BIT, 0),
        MakeQueueFamily(VK_QUEUE_TRANSFER_BIT, 0),
    };
    const VulkanQueryPool::TimestampSupport zeroSupport =
        VulkanQueryPool::TimestampSupport::FromQueueFamilies(zeroBitFamilies, 1.0);
    EXPECT_FALSE(zeroSupport.AnyFamilySupported());
    EXPECT_FALSE(zeroSupport.SupportsQueueFamily(0));
    EXPECT_FALSE(zeroSupport.SupportsQueueFamily(1));

    const std::vector<VkQueueFamilyProperties> validFamilies = {
        MakeQueueFamily(VK_QUEUE_GRAPHICS_BIT, 64),
    };
    const VulkanQueryPool::TimestampSupport zeroPeriod =
        VulkanQueryPool::TimestampSupport::FromQueueFamilies(validFamilies, 0.0);
    EXPECT_FALSE(zeroPeriod.AnyFamilySupported());
    EXPECT_FALSE(zeroPeriod.SupportsQueueFamily(0));

    const VulkanQueryPool::TimestampSupport negativePeriod =
        VulkanQueryPool::TimestampSupport::FromQueueFamilies(validFamilies, -1.0);
    EXPECT_FALSE(negativePeriod.AnyFamilySupported());
    EXPECT_FALSE(negativePeriod.SupportsQueueFamily(0));

    const VulkanQueryPool::TimestampSupport emptySupport =
        VulkanQueryPool::TimestampSupport::FromQueueFamilies({}, 1.0);
    EXPECT_FALSE(emptySupport.AnyFamilySupported());
    EXPECT_FALSE(emptySupport.SupportsQueueFamily(0));
}

TEST(VulkanQueryPoolTimestampSupport, TrySpanTicksHandles36Bit48BitAnd64BitWraparound)
{
    using TimestampSupport = VulkanQueryPool::TimestampSupport;
    uint64_t ticks = 0;

    // 36-bit counter wraparound across 2^36.
    constexpr uint64_t k36BitLimit = uint64_t{1} << 36;
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(k36BitLimit - 10, 20, 36, ticks));
    EXPECT_EQ(ticks, 30u);
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(k36BitLimit - 1, 0, 36, ticks));
    EXPECT_EQ(ticks, 1u);
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(100, 250, 36, ticks));
    EXPECT_EQ(ticks, 150u);
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(100, 100, 36, ticks));
    EXPECT_EQ(ticks, 0u);

    // Upper bits above timestampValidBits do not affect the modulo difference.
    const uint64_t dirtyBegin = (uint64_t{0x5555} << 36) | (k36BitLimit - 10);
    const uint64_t dirtyEnd = (uint64_t{0xAAAA} << 36) | 20;
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(dirtyBegin, dirtyEnd, 36, ticks));
    EXPECT_EQ(ticks, 30u);

    // 48-bit counter wraparound across 2^48.
    constexpr uint64_t k48BitLimit = uint64_t{1} << 48;
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(k48BitLimit - 100, 50, 48, ticks));
    EXPECT_EQ(ticks, 150u);

    // 64-bit counter wraparound across UINT64_MAX (no 1ull << 64 shift).
    constexpr uint64_t kMax64 = std::numeric_limits<uint64_t>::max();
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(kMax64 - 9, 10, 64, ticks));
    EXPECT_EQ(ticks, 20u);
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(kMax64, 0, 64, ticks));
    EXPECT_EQ(ticks, 1u);

    // Unsupported family (0 valid bits) is refused.
    EXPECT_FALSE(TimestampSupport::TrySpanTicksForValidBits(10, 40, 0, ticks));
}

TEST(VulkanQueryPoolTimestampSupport, TrySpanTicksSelectsWritingQueueFamilyWidth)
{
    const std::vector<VkQueueFamilyProperties> families = {
        MakeQueueFamily(VK_QUEUE_GRAPHICS_BIT, 36),
        MakeQueueFamily(VK_QUEUE_TRANSFER_BIT, 0),
        MakeQueueFamily(VK_QUEUE_COMPUTE_BIT, 48),
    };
    const VulkanQueryPool::TimestampSupport support =
        VulkanQueryPool::TimestampSupport::FromQueueFamilies(families, 1.0);

    constexpr uint64_t k36BitLimit = uint64_t{1} << 36;
    constexpr uint64_t k48BitLimit = uint64_t{1} << 48;
    uint64_t ticks = 0;

    EXPECT_TRUE(support.TrySpanTicks(k36BitLimit - 10, 20, 0, ticks));
    EXPECT_EQ(ticks, 30u);
    EXPECT_FALSE(support.TrySpanTicks(100, 200, 1, ticks));
    EXPECT_FALSE(support.TrySpanTicks(10, 20, 1, ticks));
    EXPECT_TRUE(support.TrySpanTicks(k48BitLimit - 100, 50, 2, ticks));
    EXPECT_EQ(ticks, 150u);
    EXPECT_FALSE(support.TrySpanTicks(100, 200, VK_QUEUE_FAMILY_IGNORED, ticks));
}

TEST(VulkanQueryPoolTimestampSupport, TrySpanTicksRejectsDeltasBeyondHalfCounterRange)
{
    using TimestampSupport = VulkanQueryPool::TimestampSupport;

    constexpr uint64_t k36BitLimit = uint64_t{1} << 36;
    constexpr uint64_t k36BitHalf = uint64_t{1} << 35;
    uint64_t ticks = 0;

    // Legitimate forward span, short 36-bit wrap, and exact half-range boundary succeed.
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(100, 250, 36, ticks));
    EXPECT_EQ(ticks, 150u);
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(k36BitLimit - 10, 20, 36, ticks));
    EXPECT_EQ(ticks, 30u);
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(0, k36BitHalf, 36, ticks));
    EXPECT_EQ(ticks, k36BitHalf);

    // End before begin (direct or across counter wrap) produces a delta beyond half the range and is refused.
    ticks = 777u;
    EXPECT_FALSE(TimestampSupport::TrySpanTicksForValidBits(200, 100, 36, ticks));
    EXPECT_EQ(ticks, 777u);
    EXPECT_FALSE(TimestampSupport::TrySpanTicksForValidBits(100, k36BitLimit - 100, 36, ticks));
    EXPECT_EQ(ticks, 777u);
    EXPECT_FALSE(TimestampSupport::TrySpanTicksForValidBits(k36BitHalf - 1, 0, 36, ticks));

    // 64-bit short wrap succeeds, exact half-range succeeds, direct and wrapped inverted pairs are refused.
    constexpr uint64_t kMax64 = std::numeric_limits<uint64_t>::max();
    constexpr uint64_t k64BitHalf = uint64_t{1} << 63;
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(kMax64 - 9, 10, 64, ticks));
    EXPECT_EQ(ticks, 20u);
    EXPECT_TRUE(TimestampSupport::TrySpanTicksForValidBits(0, k64BitHalf, 64, ticks));
    EXPECT_EQ(ticks, k64BitHalf);
    EXPECT_FALSE(TimestampSupport::TrySpanTicksForValidBits(1000, 999, 64, ticks));
    EXPECT_FALSE(TimestampSupport::TrySpanTicksForValidBits(10, kMax64 - 9, 64, ticks));

    // Zero valid bits and unsupported queue families are refused.
    EXPECT_FALSE(TimestampSupport::TrySpanTicksForValidBits(10, 20, 0, ticks));
    const std::vector<VkQueueFamilyProperties> families = {
        MakeQueueFamily(VK_QUEUE_GRAPHICS_BIT, 36),
        MakeQueueFamily(VK_QUEUE_TRANSFER_BIT, 0),
    };
    const TimestampSupport support = TimestampSupport::FromQueueFamilies(families, 1.0);
    EXPECT_TRUE(support.TrySpanTicks(k36BitLimit - 10, 20, 0, ticks));
    EXPECT_EQ(ticks, 30u);
    EXPECT_FALSE(support.TrySpanTicks(200, 100, 0, ticks));
    EXPECT_FALSE(support.TrySpanTicks(100, k36BitLimit - 100, 0, ticks));
    EXPECT_FALSE(support.TrySpanTicks(10, 20, 1, ticks));
}

TEST(VulkanQueryPool, WriteTimestampRefusesQueueFamilyWithZeroValidBits)
{
    std::unique_ptr<IDevice> device = CreateHeadlessVulkanDevice();
    if (!device)
        GTEST_SKIP() << "no headless Vulkan device available";

    auto& vkDevice = static_cast<VulkanDevice&>(*device);
    const uint32_t graphicsFamily = vkDevice.GetGraphicsQueueFamilyIndex();
    ASSERT_NE(graphicsFamily, VK_QUEUE_FAMILY_IGNORED);

    // Another family supports timestamps while the command list's family reports 0 valid bits.
    std::vector<VkQueueFamilyProperties> families(static_cast<size_t>(graphicsFamily) + 2);
    families[graphicsFamily] = MakeQueueFamily(VK_QUEUE_GRAPHICS_BIT, 0);
    families[graphicsFamily + 1] = MakeQueueFamily(VK_QUEUE_COMPUTE_BIT, 36);

    IQueryPool::Config config{};
    config.FramesInFlight = 1;
    config.MaxTimestampQueries = 16;
    config.SupportsHostQueryReset = true;

    VulkanQueryPool pool(vkDevice.GetVkDevice(), vkDevice.GetVkPhysicalDevice(),
                         VulkanQueryPool::TimestampSupport::FromQueueFamilies(families, 1.0), config);
    ASSERT_TRUE(pool.Initialize());
    ASSERT_TRUE(pool.IsValid());

    pool.BeginFrame(0);
    std::unique_ptr<CommandList> commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_NE(commandList, nullptr);
    commandList->Begin();

    EXPECT_FALSE(pool.SupportsTimestamps(commandList.get()));
    EXPECT_EQ(pool.WriteTimestamp(commandList.get(), TimestampPoint::SpanBegin, "Unsupported"), UINT32_MAX);

    auto* vkCommandList = static_cast<VulkanCommandList*>(commandList.get());
    EXPECT_EQ(pool.WriteTimestampRaw(vkCommandList->GetVkCommandBuffer(), graphicsFamily, "UnsupportedRaw"),
              UINT32_MAX);

    commandList->End();
    pool.Shutdown();
    device->Shutdown();
}

TEST(VulkanQueryPool, WriteTimestampAndSpanTicksSucceedOnSupportedQueueFamily)
{
    std::unique_ptr<IDevice> device = CreateHeadlessVulkanDevice();
    if (!device)
        GTEST_SKIP() << "no headless Vulkan device available";

    auto& vkDevice = static_cast<VulkanDevice&>(*device);
    const uint32_t graphicsFamily = vkDevice.GetGraphicsQueueFamilyIndex();
    ASSERT_NE(graphicsFamily, VK_QUEUE_FAMILY_IGNORED);

    std::vector<VkQueueFamilyProperties> families(static_cast<size_t>(graphicsFamily) + 2);
    families[graphicsFamily] = MakeQueueFamily(VK_QUEUE_GRAPHICS_BIT, 36);
    families[graphicsFamily + 1] = MakeQueueFamily(VK_QUEUE_TRANSFER_BIT, 0);

    IQueryPool::Config config{};
    config.FramesInFlight = 1;
    config.MaxTimestampQueries = 16;
    config.SupportsHostQueryReset = false;

    VulkanQueryPool pool(vkDevice.GetVkDevice(), vkDevice.GetVkPhysicalDevice(),
                         VulkanQueryPool::TimestampSupport::FromQueueFamilies(families, 1.0), config);
    ASSERT_TRUE(pool.Initialize());
    ASSERT_TRUE(pool.IsValid());

    pool.BeginFrame(0);
    std::unique_ptr<CommandList> commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_NE(commandList, nullptr);
    commandList->Begin();
    pool.ResetQueries(commandList.get());

    EXPECT_TRUE(pool.SupportsTimestamps(commandList.get()));
    const uint32_t beginQuery = pool.WriteTimestamp(commandList.get(), TimestampPoint::SpanBegin, "Begin");
    const uint32_t endQuery = pool.WriteTimestamp(commandList.get(), TimestampPoint::SpanEnd, "End");
    ASSERT_NE(beginQuery, UINT32_MAX);
    ASSERT_NE(endQuery, UINT32_MAX);

    commandList->End();
    device->ExecuteCommandLists({commandList.get()});
    device->WaitForIdle();

    // Uncached span resolution before BeginFrame collects the slot.
    uint64_t uncachedTicks = 0;
    ASSERT_TRUE(pool.GetTimestampSpanTicks(beginQuery, endQuery, uncachedTicks));

    // Cached span resolution after BeginFrame collects the slot and clears active query descriptors.
    pool.BeginFrame(0);
    uint64_t cachedTicks = 0;
    ASSERT_TRUE(pool.GetTimestampSpanTicks(beginQuery, endQuery, cachedTicks));
    EXPECT_EQ(cachedTicks, uncachedTicks);
    if (cachedTicks > 0)
    {
        uint64_t invertedTicks = 0;
        EXPECT_FALSE(pool.GetTimestampSpanTicks(endQuery, beginQuery, invertedTicks));
    }

    pool.Shutdown();
    device->Shutdown();
}

TEST(VulkanDeviceFrameEndPeriod, OlderOrEqualReadGivesNoPeriod)
{
    std::unique_ptr<IDevice> device = CreateHeadlessVulkanDevice();
    if (!device)
        GTEST_SKIP() << "no headless Vulkan device available";

    auto& vkDevice = static_cast<VulkanDevice&>(*device);
    IQueryPool* queryPool = device->GetQueryPool();
    const uint32_t graphicsFamily = vkDevice.GetGraphicsQueueFamilyIndex();
    ASSERT_NE(graphicsFamily, VK_QUEUE_FAMILY_IGNORED);

    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(vkDevice.GetVkPhysicalDevice(), &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(vkDevice.GetVkPhysicalDevice(), &familyCount, families.data());
    ASSERT_LT(graphicsFamily, familyCount);
    const uint32_t validBits = families[graphicsFamily].timestampValidBits;
    if (!queryPool || !queryPool->IsValid() || validBits == 0)
        GTEST_SKIP() << "graphics queue family does not report timestamps";

    IDevice::FrameSyncTimings sync{};

    // First read establishes the baseline and reports no period.
    vkDevice.RecordFrameEndTimestamp(1000u);
    ASSERT_TRUE(device->GetLastFrameSyncTimings(sync));
    EXPECT_DOUBLE_EQ(sync.frameGpuPeriodMs, 0.0);

    // Forward read computes the elapsed frame period.
    vkDevice.RecordFrameEndTimestamp(1500u);
    ASSERT_TRUE(device->GetLastFrameSyncTimings(sync));
    EXPECT_DOUBLE_EQ(sync.frameGpuPeriodMs, queryPool->TimestampToMs(500u));

    // Read older than the previous read gives no period instead of a full-counter delta.
    vkDevice.RecordFrameEndTimestamp(1400u);
    ASSERT_TRUE(device->GetLastFrameSyncTimings(sync));
    EXPECT_DOUBLE_EQ(sync.frameGpuPeriodMs, 0.0);

    // Equal read gives no period.
    vkDevice.RecordFrameEndTimestamp(1400u);
    ASSERT_TRUE(device->GetLastFrameSyncTimings(sync));
    EXPECT_DOUBLE_EQ(sync.frameGpuPeriodMs, 0.0);

    // Next forward read resumes reporting the period from the latest timestamp.
    vkDevice.RecordFrameEndTimestamp(1700u);
    ASSERT_TRUE(device->GetLastFrameSyncTimings(sync));
    EXPECT_DOUBLE_EQ(sync.frameGpuPeriodMs, queryPool->TimestampToMs(300u));

    // Short wraparound forward reports the wrapped period; wrap-crossing older read gives no period.
    const uint64_t counterMask =
        validBits >= 64u ? std::numeric_limits<uint64_t>::max() : ((uint64_t{1} << validBits) - 1u);
    vkDevice.RecordFrameEndTimestamp(counterMask - 9u);
    vkDevice.RecordFrameEndTimestamp(10u);
    ASSERT_TRUE(device->GetLastFrameSyncTimings(sync));
    EXPECT_DOUBLE_EQ(sync.frameGpuPeriodMs, queryPool->TimestampToMs(20u));

    vkDevice.RecordFrameEndTimestamp(counterMask - 9u);
    ASSERT_TRUE(device->GetLastFrameSyncTimings(sync));
    EXPECT_DOUBLE_EQ(sync.frameGpuPeriodMs, 0.0);

    device->Shutdown();
}
