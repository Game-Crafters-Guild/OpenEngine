// A large BarrierBatch takes its barrier arrays from the calling thread's scratch, so a thread keeps no barrier
// storage between calls. Two new lists record the same batch on a new thread; a third call repeats it on the second list.
// A single Barrier records without a heap request of its own.

#include "Memory/AllocationCountScope.h"
#include "Memory/ScratchScope.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Vulkan/VulkanCommandList.h"
#include "Vulkan/VulkanDevice/VulkanDevice.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <memory_resource>
#include <numeric>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace
{
using namespace GameEngine::Rendering;
namespace Memory = GameEngine::Memory;

// Copies per barrier kind in the counted batch: more than the warm-up's one, so storage that a thread keeps must grow.
constexpr uint32_t kCopiesPerKind = 64;
// Covers the counted batch's scratch, so the thread's arena does not grow during the counted calls.
constexpr std::size_t kWarmScratchBytes = 256 * 1024;
constexpr uint32_t kCallerValues = 32;
constexpr const char* kNoSynchronization2 = "GE_VK_NO_SYNCHRONIZATION2";

// Sets a variable of this process, or removes it when value is nullopt.
void SetProcessVariable(const char* name, const std::optional<std::string>& value)
{
#if defined(_WIN32)
    _putenv_s(name, value ? value->c_str() : ""); // an empty value removes the variable
#else
    if (value)
        setenv(name, value->c_str(), 1);
    else
        unsetenv(name);
#endif
}

struct BarrierPathParam
{
    const char* Name;
    const char* SwitchValue;
    bool ExpectSynchronization2Disabled;
};

// The parameter sets GE_VK_NO_SYNCHRONIZATION2 to test both the synchronization2 path (including
// textual false values under Platform::EnvironmentSwitchEnabled) and the fallback path without it.
class BarrierBatchAllocationTest : public ::testing::TestWithParam<BarrierPathParam>
{
  protected:
    void SetUp() override
    {
        if (const char* saved = std::getenv(kNoSynchronization2))
            m_SavedNoSynchronization2 = saved;
        SetProcessVariable(kNoSynchronization2, std::string(GetParam().SwitchValue));

        DeviceDesc desc{};
        desc.applicationName = "BarrierBatchAllocationTests";
        desc.preferredAPI = GraphicsAPI::Vulkan;
        desc.enableDynamicRendering = true;
        desc.enableSwapchain = false;
        m_Device = DeviceFactory::CreateDevice(desc);
        if (!m_Device || !m_Device->Initialize(desc) || !dynamic_cast<VulkanDevice*>(m_Device.get()))
        {
            m_Device.reset();
            GTEST_SKIP() << "no headless Vulkan device";
        }
        auto* vulkanDevice = static_cast<VulkanDevice*>(m_Device.get());
        if (GetParam().ExpectSynchronization2Disabled)
        {
            ASSERT_FALSE(vulkanDevice->SupportsSynchronization2());
        }
        else if (std::string(GetParam().SwitchValue) == "false")
        {
            ASSERT_TRUE(vulkanDevice->SupportsSynchronization2());
        }

        BufferDesc bufferDesc{};
        bufferDesc.size = 256;
        bufferDesc.usage = static_cast<uint32_t>(BufferUsage::TransferSrc) | static_cast<uint32_t>(BufferUsage::TransferDst);
        m_Buffer = m_Device->CreateBuffer(bufferDesc);
        ASSERT_TRUE(m_Buffer.IsValid());

        TextureDesc textureDesc{};
        textureDesc.width = 4;
        textureDesc.height = 4;
        textureDesc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
        textureDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        textureDesc.debugName = "BarrierBatchAllocationTests.Texture";
        m_Texture = m_Device->CreateTexture(textureDesc);
        ASSERT_TRUE(m_Texture.IsValid());
    }

    void TearDown() override
    {
        SetProcessVariable(kNoSynchronization2, m_SavedNoSynchronization2);
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (m_Texture.IsValid())
            m_Device->DestroyTexture(m_Texture);
        if (m_Buffer.IsValid())
            m_Device->DestroyBuffer(m_Buffer);
        m_Device->Shutdown();
    }

    // Identical memory, buffer and image barriers. With synchronization2 the batch merges each kind to one after
    // its array holds all copies; without it the batch records every copy.
    std::vector<ResourceBarrier> MakeBatch(uint32_t copiesPerKind) const
    {
        const ResourceBarrier memoryBarrier = ResourceBarrier::CreateMemoryBarrier(
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT);
        const ResourceBarrier bufferBarrier =
            ResourceBarrier::CreateBufferBarrier(m_Buffer, ResourceState::CopyDest, ResourceState::CopySource);
        // The graph's layout rule: every copy resolves the same old layout, so the copies merge.
        ResourceBarrier imageBarrier =
            ResourceBarrier::CreateTextureBarrier(m_Texture, ResourceState::Undefined, ResourceState::CopyDest);
        imageBarrier.rgAuthoritativeLayout = true;

        std::vector<ResourceBarrier> batch;
        batch.reserve(copiesPerKind * 3);
        batch.insert(batch.end(), copiesPerKind, memoryBarrier);
        batch.insert(batch.end(), copiesPerKind, bufferBarrier);
        batch.insert(batch.end(), copiesPerKind, imageBarrier);
        return batch;
    }

    struct BatchCounts
    {
        uint64_t First = 0;
        uint64_t Next = 0;
        uint64_t Later = 0;
        uint64_t DirectCommand = 0;
        bool CallerValuesKept = false;
    };

    // Records the barrier command that BarrierBatch emits for MakeBatch(copiesPerKind), but directly: one barrier per
    // kind with synchronization2 (the batch merges the copies), all copies without it. The count is the driver's
    // record of the command, and a loaded layer's, so it is the bound for a later batch on any driver.
    uint64_t CountDirectBarrierCommand(CommandList& list, uint32_t copiesPerKind) const
    {
        auto* vulkanDevice = static_cast<VulkanDevice*>(m_Device.get());
        const VkCommandBuffer commandBuffer = static_cast<VulkanCommandList&>(list).GetVkCommandBuffer();
        const VkBuffer buffer = vulkanDevice->GetVkBuffer(m_Buffer);
        const VkImage image = vulkanDevice->GetVkImage(m_Texture);
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vulkanDevice->SupportsSynchronization2())
        {
            const VkMemoryBarrier2 memoryBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT,  VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT,  VK_ACCESS_2_TRANSFER_READ_BIT};
            const VkBufferMemoryBarrier2 bufferBarrier{
                VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buffer, 0, VK_WHOLE_SIZE};
            const VkImageMemoryBarrier2 imageBarrier{
                VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image, range};
            VkDependencyInfo dependency{};
            dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dependency.memoryBarrierCount = 1;
            dependency.pMemoryBarriers = &memoryBarrier;
            dependency.bufferMemoryBarrierCount = 1;
            dependency.pBufferMemoryBarriers = &bufferBarrier;
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &imageBarrier;
            const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
            vulkanDevice->GetCmdPipelineBarrier2()(commandBuffer, &dependency);
            return count.Count();
        }
        const std::vector<VkMemoryBarrier> memoryBarriers(
            copiesPerKind, VkMemoryBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT,
                                           VK_ACCESS_TRANSFER_READ_BIT});
        const std::vector<VkBufferMemoryBarrier> bufferBarriers(
            copiesPerKind, VkBufferMemoryBarrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
                                                 VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buffer, 0,
                                                 VK_WHOLE_SIZE});
        const std::vector<VkImageMemoryBarrier> imageBarriers(
            copiesPerKind, VkImageMemoryBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0,
                                                VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
                                                VK_QUEUE_FAMILY_IGNORED, image, range});
        const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
        vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, copiesPerKind, memoryBarriers.data(), copiesPerKind,
                             bufferBarriers.data(), copiesPerKind, imageBarriers.data());
        return count.Count();
    }

    // Runs on a thread that has recorded nothing: warms its scratch, records a small batch, then counts the
    // allocations of `batch` on two new lists and again on the second list. The second call runs inside a caller's
    // open scope.
    void RecordBatches(const std::vector<ResourceBarrier>& warmBatch, const std::vector<ResourceBarrier>& batch,
                       BatchCounts& counts)
    {
        {
            Memory::ScratchScope warmScratch;
            warmScratch.Allocate(kWarmScratchBytes);
        }
        std::unique_ptr<CommandList> warmList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        std::unique_ptr<CommandList> firstList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        std::unique_ptr<CommandList> nextList = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        warmList->Begin();
        firstList->Begin();
        nextList->Begin();
        warmList->BarrierBatch(warmBatch);
        // Debug builds log every barrier on the device: clearing keeps the log's capacity, so it does not grow.
        auto* vulkanDevice = static_cast<VulkanDevice*>(m_Device.get());
        vulkanDevice->ClearDebugBarriers();
        {
            const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
            firstList->BarrierBatch(batch);
            counts.First = count.Count();
        }
        vulkanDevice->ClearDebugBarriers();
        {
            Memory::ScratchScope callerScratch;
            std::pmr::vector<uint32_t> callerValues(kCallerValues, 0u, &callerScratch.Resource());
            std::iota(callerValues.begin(), callerValues.end(), 0u);
            {
                const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
                nextList->BarrierBatch(batch);
                counts.Next = count.Count();
            }
            counts.CallerValuesKept = callerValues.front() == 0u && callerValues.back() == kCallerValues - 1;
        }
        vulkanDevice->ClearDebugBarriers();
        {
            const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
            nextList->BarrierBatch(batch);
            counts.Later = count.Count();
        }
        counts.DirectCommand = CountDirectBarrierCommand(*nextList, kCopiesPerKind);
        warmList->End();
        firstList->End();
        nextList->End();
    }

    // A new thread, because only a thread that has recorded no barrier shows what a thread keeps from its first batch.
    BatchCounts RecordOnNewThread()
    {
        const std::vector<ResourceBarrier> warmBatch = MakeBatch(1);
        const std::vector<ResourceBarrier> batch = MakeBatch(kCopiesPerKind);
        BatchCounts counts;
        std::thread recorder([&] { RecordBatches(warmBatch, batch, counts); });
        recorder.join();
        return counts;
    }

    std::optional<std::string> m_SavedNoSynchronization2;
    std::unique_ptr<IDevice> m_Device;
    BufferHandle m_Buffer{};
    TextureHandle m_Texture{};
};

std::string BarrierPathName(const ::testing::TestParamInfo<BarrierPathParam>& info)
{
    return info.param.Name;
}

TEST_P(BarrierBatchAllocationTest, AThreadsFirstLargeBarrierBatchAllocatesNoMoreThanItsNext)
{
    const BatchCounts counts = RecordOnNewThread();
    EXPECT_EQ(counts.First, counts.Next);
    EXPECT_TRUE(counts.CallerValuesKept);
}

// A buffer that BarrierBatch takes from the heap on every call adds to each later batch on a list.
TEST_P(BarrierBatchAllocationTest, ALaterLargeBarrierBatchOnAListAllocatesOnlyTheDriversRecord)
{
    const BatchCounts counts = RecordOnNewThread();
    EXPECT_LE(counts.Later, counts.DirectCommand);
}

// A pass places single barriers in every frame. A warm single barrier asks the heap for no more than the driver's
// record of a direct barrier command.
TEST_P(BarrierBatchAllocationTest, AWarmSingleBarrierAllocatesOnlyTheDriversRecord)
{
    std::unique_ptr<CommandList> list = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    list->Begin();
    const ResourceBarrier barrier =
        ResourceBarrier::CreateBufferBarrier(m_Buffer, ResourceState::CopyDest, ResourceState::CopySource);
    list->Barrier(barrier);
    // Debug builds log every barrier on the device: clearing keeps the log's capacity, so it does not grow.
    static_cast<VulkanDevice*>(m_Device.get())->ClearDebugBarriers();
    uint64_t singleBarrier = 0;
    {
        const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
        list->Barrier(barrier);
        singleBarrier = count.Count();
    }
    const uint64_t directCommand = CountDirectBarrierCommand(*list, 1);
    list->End();
    EXPECT_LE(singleBarrier, directCommand);
}

INSTANTIATE_TEST_SUITE_P(
    BarrierPaths, BarrierBatchAllocationTest,
    ::testing::Values(BarrierPathParam{"Synchronization2", "0", false},
                      BarrierPathParam{"Synchronization2SwitchFalse", "false", false},
                      BarrierPathParam{"WithoutSynchronization2", "1", true}),
    BarrierPathName);

} // namespace
