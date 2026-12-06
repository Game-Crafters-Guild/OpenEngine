// Record time of BarrierBatch on a Vulkan command list. Run it in Release; other configurations only show that it runs.
// Each row records batches of N barriers on distinct resources: "first" is the first call on a new list, "steady" a
// later call on a list that each repetition resets. The bench prints one line per row and asserts only sanity.

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Vulkan/VulkanDevice/VulkanDevice.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

#include <gtest/gtest.h>

namespace
{
using namespace GameEngine::Rendering;
using SteadyClock = std::chrono::steady_clock;

constexpr uint32_t kBatchSizes[] = {1, 8, 64, 192};
// Half of the largest batch: each image barrier and each buffer barrier names its own resource, so none merge.
constexpr uint32_t kResourcesPerKind = 96;
constexpr uint32_t kWarmupRepetitions = 20;
constexpr uint32_t kFirstCallRepetitions = 200;
constexpr uint32_t kSteadyRepetitions = 500;
// Later calls timed as one reading, so a reading of the smallest batch is far above the clock's resolution.
constexpr uint32_t kSteadyCallsPerRepetition = 8;

double ElapsedNs(SteadyClock::time_point start, SteadyClock::time_point end)
{
    return std::chrono::duration<double, std::nano>(end - start).count();
}

double Percentile(std::vector<double> values, double fraction)
{
    const std::size_t index = static_cast<std::size_t>(fraction * static_cast<double>(values.size() - 1));
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(index), values.end());
    return values[index];
}

class BarrierBatchBench : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        DeviceDesc desc{};
        desc.applicationName = "BarrierBatchBench";
        desc.preferredAPI = GraphicsAPI::Vulkan;
        desc.enableDynamicRendering = true;
        desc.enableSwapchain = false;
        m_Device = DeviceFactory::CreateDevice(desc);
        if (!m_Device || !m_Device->Initialize(desc) || !dynamic_cast<VulkanDevice*>(m_Device.get()))
        {
            m_Device.reset();
            GTEST_SKIP() << "no headless Vulkan device";
        }
        for (uint32_t i = 0; i < kResourcesPerKind; ++i)
        {
            TextureDesc textureDesc{};
            textureDesc.width = 4;
            textureDesc.height = 4;
            textureDesc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
            textureDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
            textureDesc.debugName = "BarrierBatchBench.Texture";
            m_Textures.push_back(m_Device->CreateTexture(textureDesc));
            ASSERT_TRUE(m_Textures.back().IsValid());

            BufferDesc bufferDesc{};
            bufferDesc.size = 256;
            bufferDesc.usage =
                static_cast<uint32_t>(BufferUsage::TransferSrc) | static_cast<uint32_t>(BufferUsage::TransferDst);
            m_Buffers.push_back(m_Device->CreateBuffer(bufferDesc));
            ASSERT_TRUE(m_Buffers.back().IsValid());
        }
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (const TextureHandle texture : m_Textures)
            m_Device->DestroyTexture(texture);
        for (const BufferHandle buffer : m_Buffers)
            m_Device->DestroyBuffer(buffer);
        m_Device->Shutdown();
    }

    // Image and buffer barriers in turn, each on its own resource; a batch of one is one image barrier.
    std::vector<ResourceBarrier> MakeBatch(uint32_t size) const
    {
        std::vector<ResourceBarrier> batch;
        batch.reserve(size);
        for (uint32_t i = 0; i < size; ++i)
        {
            if (i % 2 == 0)
            {
                // The graph's layout rule: the barrier gives the old layout.
                ResourceBarrier barrier = ResourceBarrier::CreateTextureBarrier(
                    m_Textures[i / 2], ResourceState::Undefined, ResourceState::CopyDest);
                barrier.rgAuthoritativeLayout = true;
                batch.push_back(barrier);
            }
            else
            {
                batch.push_back(
                    ResourceBarrier::CreateBufferBarrier(m_Buffers[i / 2], ResourceState::CopyDest, ResourceState::CopySource));
            }
        }
        return batch;
    }

    // Debug builds log every barrier on the device; clearing the log keeps a long run's memory flat.
    void ClearBarrierLog() { static_cast<VulkanDevice*>(m_Device.get())->ClearDebugBarriers(); }

    // One reading per new list: its first BarrierBatch call.
    std::vector<double> TimeFirstCalls(const std::vector<ResourceBarrier>& batch, uint32_t repetitions)
    {
        std::vector<double> readings;
        readings.reserve(repetitions);
        for (uint32_t repetition = 0; repetition < repetitions; ++repetition)
        {
            std::unique_ptr<CommandList> list = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
            list->Begin();
            const SteadyClock::time_point start = SteadyClock::now();
            list->BarrierBatch(batch);
            const SteadyClock::time_point end = SteadyClock::now();
            list->End();
            readings.push_back(ElapsedNs(start, end));
            ClearBarrierLog();
        }
        return readings;
    }

    // One list; each repetition resets it with Begin, records one call, then reads the mean of the next calls.
    std::vector<double> TimeSteadyCalls(const std::vector<ResourceBarrier>& batch, uint32_t repetitions)
    {
        std::unique_ptr<CommandList> list = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        std::vector<double> readings;
        readings.reserve(repetitions);
        for (uint32_t repetition = 0; repetition < repetitions; ++repetition)
        {
            list->Begin();
            list->BarrierBatch(batch);
            const SteadyClock::time_point start = SteadyClock::now();
            for (uint32_t call = 0; call < kSteadyCallsPerRepetition; ++call)
                list->BarrierBatch(batch);
            const SteadyClock::time_point end = SteadyClock::now();
            list->End();
            readings.push_back(ElapsedNs(start, end) / kSteadyCallsPerRepetition);
            ClearBarrierLog();
        }
        return readings;
    }

    std::unique_ptr<IDevice> m_Device;
    std::vector<TextureHandle> m_Textures;
    std::vector<BufferHandle> m_Buffers;
};

TEST_F(BarrierBatchBench, BENCHMARK_RecordTime)
{
    for (const uint32_t size : kBatchSizes)
    {
        const std::vector<ResourceBarrier> batch = MakeBatch(size);
        TimeFirstCalls(batch, kWarmupRepetitions);
        TimeSteadyCalls(batch, kWarmupRepetitions);
        const std::vector<double> first = TimeFirstCalls(batch, kFirstCallRepetitions);
        const std::vector<double> steady = TimeSteadyCalls(batch, kSteadyRepetitions);
        ASSERT_EQ(first.size(), kFirstCallRepetitions);
        ASSERT_EQ(steady.size(), kSteadyRepetitions);
        std::printf("[barrier-bench] size=%u first_p50_ns=%.0f first_p90_ns=%.0f steady_p50_ns=%.1f steady_p90_ns=%.1f\n",
                    size, Percentile(first, 0.5), Percentile(first, 0.9), Percentile(steady, 0.5),
                    Percentile(steady, 0.9));
    }
}

} // namespace
