// GPU resource lifetime: destruction is always deferred outside teardown.
//
// The device destroys buffers/textures/views/samplers/pipelines by queueing them against
// the value each queue's next submit will signal, or against a frame slot's
// fence on a device with no timeline semaphore. Nothing in the runtime bypasses
// that. These tests pin the observable contract via IDevice::GetResourcePoolStats.

#include <gtest/gtest.h>

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Source/Vulkan/VulkanDevice/VulkanDevice.h"
#include "TestUtils.h"
#include "Tests/ScopedEnvVar.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

using namespace GameEngine::Rendering;
using GameEngine::Rendering::Tests::CreateStorageComputePipeline;

namespace
{
void SetEnvVar(const char* key, const char* value)
{
#if defined(_WIN32)
    _putenv_s(key, value);
#else
    setenv(key, value, 1);
#endif
}

// Create + initialize a headless Vulkan device, or nullptr if none is available.
std::unique_ptr<IDevice> MakeHeadlessDevice()
{
    SetEnvVar("GE_HEADLESS_TEST", "1");
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.enableDynamicRendering = true;
    dd.allowFaultInjectionFromEnvironment = true;
    auto dev = DeviceFactory::CreateDevice(dd);
    if (!dev || !dev->Initialize(dd))
    {
        return nullptr;
    }
    return dev;
}

// One submitted frame, so the queues have GPU work for a destroy to outlive.
void RunOneFrame(IDevice& dev)
{
    if (!dev.BeginFrame())
    {
        return;
    }
    auto cl = dev.CreateCommandList(IDevice::QueueType::Graphics);
    if (cl)
    {
        cl->Begin();
        cl->End();
        std::vector<CommandList*> lists{cl.get()};
        dev.ExecuteCommandLists(lists);
    }
    dev.Present();
}

TextureHandle MakeTexture(IDevice& dev)
{
    TextureDesc td{};
    td.width = 4;
    td.height = 4;
    td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    return dev.CreateTexture(td);
}

BufferHandle MakeBuffer(IDevice& dev)
{
    BufferDesc bd{};
    bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    return dev.CreateBuffer(bd);
}

// Device-local copy destination: UpdateBuffer cannot map this, so it must route
// through a staging buffer and defer that staging buffer's destruction.
BufferHandle MakeDeviceLocalBuffer(IDevice& dev, size_t size)
{
    BufferDesc bd{};
    bd.size = size;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferDst);
    bd.memoryUsage = BufferMemoryUsage::DeviceLocal;
    return dev.CreateBuffer(bd);
}

SamplerHandle MakeSampler(IDevice& dev)
{
    SamplerDesc sd{};
    return dev.CreateSampler(sd);
}

// Runs frames until the deferred buffer, texture and pipeline queues are back at `baseline`.
bool RetireDeferredDestroys(IDevice& dev, const IDevice::ResourcePoolStats& baseline)
{
    constexpr int kMaxRetireFrames = 16;
    for (int frame = 0; frame < kMaxRetireFrames; ++frame)
    {
        RunOneFrame(dev);
        const IDevice::ResourcePoolStats stats = dev.GetResourcePoolStats();
        if (stats.deferredBuffers <= baseline.deferredBuffers && stats.deferredTextures <= baseline.deferredTextures &&
            stats.deferredPipelines <= baseline.deferredPipelines)
            return true;
    }
    return false;
}
} // namespace

// Destroying a resource used by an in-flight submission must outlive that
// submission. Original coverage for the timeline-deferred path.
TEST(DeferredDestructionTimeline, DestroyAfterSubmit_IsGPUChronologicallySafe)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }

    // Offscreen texture we actually render to.
    TextureDesc td{};
    td.width = 64;
    td.height = 64;
    td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    td.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
    TextureHandle tex = dev->CreateTexture(td);
    ASSERT_TRUE(tex.IsValid());

    auto cl = dev->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(cl != nullptr);
    cl->Begin();
    RenderPassDesc rp{};
    rp.colorTargets[0] = tex;
    rp.colorTargetCount = 1;
    rp.clearColor[0] = true;
    rp.clearColorValue[0].a = 1.0f;
    cl->BeginRenderPass(rp);
    cl->EndRenderPass();
    cl->End();

    std::vector<CommandList*> lists{cl.get()};
    dev->ExecuteCommandLists(lists);

    // Immediately destroy: the backend must defer past the submission.
    dev->DestroyTexture(tex);

    ASSERT_TRUE(dev->BeginFrame());
    dev->Present();
    dev->WaitForIdle();
}

// A full GPU drain does not license immediate destruction. The deferred queue
// frees these on its next pass anyway, so the shortcut bought ~one frame of
// latency and cost the guarantee.
TEST(DeferredDestructionTimeline, DestroyAfterDrainStillDefers)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }

    // Advance the graphics timeline, then drain: the state in which the device
    // knows it is idle.
    RunOneFrame(*dev);
    dev->WaitForIdle();

    const IDevice::ResourcePoolStats before = dev->GetResourcePoolStats();

    TextureHandle tex = MakeTexture(*dev);
    BufferHandle buf = MakeBuffer(*dev);
    SamplerHandle smp = MakeSampler(*dev);
    ASSERT_TRUE(tex.IsValid());
    ASSERT_TRUE(buf.IsValid());
    ASSERT_TRUE(smp.IsValid());

    TextureViewDesc vd{};
    TextureViewHandle view = dev->CreateTextureView(tex, vd);
    ASSERT_TRUE(view.IsValid());

    dev->DestroyTextureView(view);
    dev->DestroySampler(smp);
    dev->DestroyTexture(tex);
    dev->DestroyBuffer(buf);

    const IDevice::ResourcePoolStats after = dev->GetResourcePoolStats();
    EXPECT_EQ(after.deferredTextures, before.deferredTextures + 1);
    EXPECT_EQ(after.deferredBuffers, before.deferredBuffers + 1);
    EXPECT_EQ(after.deferredTextureViews, before.deferredTextureViews + 1);
    EXPECT_EQ(after.deferredSamplers, before.deferredSamplers + 1);

    dev->WaitForIdle();
}

// Before the first submit the tags name values no queue has signaled yet, so
// every resource type is still deferred rather than freed outright — samplers
// included.
TEST(DeferredDestructionTimeline, DestroyBeforeFirstSubmitStillDefers)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }

    // Deliberately no frame has been submitted yet.
    const IDevice::ResourcePoolStats before = dev->GetResourcePoolStats();

    TextureHandle tex = MakeTexture(*dev);
    BufferHandle buf = MakeBuffer(*dev);
    SamplerHandle smp = MakeSampler(*dev);
    ASSERT_TRUE(tex.IsValid());
    ASSERT_TRUE(buf.IsValid());
    ASSERT_TRUE(smp.IsValid());

    TextureViewDesc vd{};
    TextureViewHandle view = dev->CreateTextureView(tex, vd);
    ASSERT_TRUE(view.IsValid());

    dev->DestroyTextureView(view);
    dev->DestroySampler(smp);
    dev->DestroyTexture(tex);
    dev->DestroyBuffer(buf);

    const IDevice::ResourcePoolStats after = dev->GetResourcePoolStats();
    EXPECT_EQ(after.deferredTextures, before.deferredTextures + 1);
    EXPECT_EQ(after.deferredBuffers, before.deferredBuffers + 1);
    EXPECT_EQ(after.deferredTextureViews, before.deferredTextureViews + 1);
    EXPECT_EQ(after.deferredSamplers, before.deferredSamplers + 1);

    dev->WaitForIdle();
}

// A frame slot whose fence was never armed has nothing in flight, so BeginFrame
// must drain the resources parked on it. Otherwise they survive until the next
// full device drain — and runtime code no longer performs one.
TEST(DeferredDestructionTimeline, UnarmedFrameFenceStillDrainsAtBeginFrame)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }

    // No submit yet -> the destroy parks on frame slot 0, whose fence is unarmed.
    TextureHandle tex = MakeTexture(*dev);
    BufferHandle buf = MakeBuffer(*dev);
    ASSERT_TRUE(tex.IsValid());
    ASSERT_TRUE(buf.IsValid());
    dev->DestroyTexture(tex);
    dev->DestroyBuffer(buf);

    const IDevice::ResourcePoolStats parked = dev->GetResourcePoolStats();
    ASSERT_GE(parked.deferredTextures, 1u);
    ASSERT_GE(parked.deferredBuffers, 1u);

    ASSERT_TRUE(dev->BeginFrame());

    const IDevice::ResourcePoolStats drained = dev->GetResourcePoolStats();
    EXPECT_EQ(drained.deferredTextures, parked.deferredTextures - 1);
    EXPECT_EQ(drained.deferredBuffers, parked.deferredBuffers - 1);

    dev->Present();
    dev->WaitForIdle();
}

// The destroy entry points are reached from JobSystem workers in the default
// config (ECS extraction resolves bindless textures off the render thread), so
// the deferral queues must tolerate concurrent producers. Every handed-in
// handle must land in a queue: a lost or duplicated push shows up as a count
// mismatch, a corrupted one as a crash.
TEST(DeferredDestructionTimeline, ConcurrentDestroysQueueEveryHandle)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }

    RunOneFrame(*dev);
    dev->WaitForIdle();

    constexpr int kThreads = 8;
    constexpr int kPerThread = 64;

    std::vector<std::vector<TextureHandle>> textures(kThreads);
    std::vector<std::vector<BufferHandle>> buffers(kThreads);
    std::vector<std::vector<SamplerHandle>> samplers(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        for (int i = 0; i < kPerThread; ++i)
        {
            TextureHandle tex = MakeTexture(*dev);
            BufferHandle buf = MakeBuffer(*dev);
            SamplerHandle smp = MakeSampler(*dev);
            ASSERT_TRUE(tex.IsValid());
            ASSERT_TRUE(buf.IsValid());
            ASSERT_TRUE(smp.IsValid());
            textures[t].push_back(tex);
            buffers[t].push_back(buf);
            samplers[t].push_back(smp);
        }
    }

    const IDevice::ResourcePoolStats before = dev->GetResourcePoolStats();

    std::atomic<int> ready{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        workers.emplace_back(
            [&, t]()
            {
                // Start together so the pushes actually overlap.
                ready.fetch_add(1);
                while (ready.load() < kThreads)
                {
                    std::this_thread::yield();
                }
                for (int i = 0; i < kPerThread; ++i)
                {
                    dev->DestroyTexture(textures[t][i]);
                    dev->DestroyBuffer(buffers[t][i]);
                    dev->DestroySampler(samplers[t][i]);
                }
            });
    }
    for (auto& w : workers)
    {
        w.join();
    }

    constexpr size_t kTotal = static_cast<size_t>(kThreads) * kPerThread;
    const IDevice::ResourcePoolStats after = dev->GetResourcePoolStats();
    EXPECT_EQ(after.deferredTextures, before.deferredTextures + kTotal);
    EXPECT_EQ(after.deferredBuffers, before.deferredBuffers + kTotal);
    EXPECT_EQ(after.deferredSamplers, before.deferredSamplers + kTotal);

    dev->WaitForIdle();
}

// A destroyed pipeline reads as dead at once and leaves the retire list at a BeginFrame once
// every queue has passed its tag, not only at a full drain.
TEST(DeferredDestructionTimeline, DestroyedPipelineRetiresAtBeginFrame)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }
    RunOneFrame(*dev);
    dev->WaitForIdle();

    const PipelineHandle pipeline = CreateStorageComputePipeline(*dev, "minimal_test.comp.spv", "Retire.Compute");
    ASSERT_TRUE(pipeline.IsValid());
    const IDevice::ResourcePoolStats baseline = dev->GetResourcePoolStats();

    dev->DestroyPipeline(pipeline);
    EXPECT_FALSE(dev->IsPipelineAlive(pipeline));
    ASSERT_EQ(dev->GetResourcePoolStats().deferredPipelines, baseline.deferredPipelines + 1u);

    EXPECT_TRUE(RetireDeferredDestroys(*dev, baseline)) << "the destroyed pipeline did not retire";
    dev->WaitForIdle();
}

namespace
{
// Signals `semaphore` to 1 from the transfer queue when `release` is ready, or after
// kWatchdogTimeout, so that a `BeginFrame` that waits on the graphics queue ends.
void ReleaseGraphicsQueue(IDevice& dev, SemaphoreHandle semaphore, std::future<void> release)
{
    constexpr std::chrono::seconds kWatchdogTimeout{10};
    release.wait_for(kWatchdogTimeout);
    auto signal = dev.CreateCommandList(IDevice::QueueType::Transfer);
    if (!signal)
        return;
    signal->Begin();
    signal->End();
    dev.QueueSubmit(IDevice::QueueType::Transfer, {signal.get()}, {}, {{semaphore, 1}});
}
} // namespace

// A BeginFrame while the graphics queue still runs earlier work keeps the destroyed pipeline:
// the sweep retires it only after the GPU passes its tag. The graphics queue waits on a
// semaphore that the transfer queue signals after the check.
TEST(DeferredDestructionTimeline, DestroyedPipelineStaysWhileTheGpuIsBehind)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }
    if (dev->GetTransferQueueFamilyIndex() == dev->GetGraphicsQueueFamilyIndex())
    {
        GTEST_SKIP() << "needs a transfer queue family of its own to release the waiting graphics queue";
    }
    const SemaphoreHandle gate = dev->CreateTimelineSemaphore(0);
    ASSERT_TRUE(gate.IsValid());
    const PipelineHandle pipeline = CreateStorageComputePipeline(*dev, "minimal_test.comp.spv", "Behind.Compute");
    ASSERT_TRUE(pipeline.IsValid());
    const size_t before = dev->GetResourcePoolStats().deferredPipelines;

    ASSERT_TRUE(dev->BeginFrame());
    auto blocked = dev->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(blocked);
    blocked->Begin();
    blocked->SetPipeline(pipeline);
    blocked->End();
    ASSERT_TRUE(dev->QueueSubmit(IDevice::QueueType::Graphics, {blocked.get()}, {{gate, 1}}, {}));

    std::promise<void> release;
    std::thread releaser(ReleaseGraphicsQueue, std::ref(*dev), gate, release.get_future());

    dev->DestroyPipeline(pipeline);
    dev->Present();
    const bool begun = dev->BeginFrame();
    const size_t whileBehind = dev->GetResourcePoolStats().deferredPipelines;
    release.set_value();
    releaser.join();

    EXPECT_TRUE(begun);
    EXPECT_EQ(whileBehind, before + 1u) << "the sweep retired the pipeline before the GPU passed its tag";
    dev->Present();
    dev->WaitForIdle();
    EXPECT_EQ(dev->GetResourcePoolStats().deferredPipelines, before);
    dev->DestroySemaphore(gate);
}

// Upload staging buffers retire on the transfer timeline rather than on the
// per-queue destroy tags, so they carry their own depth. This pins that depth as
// an instrument: it must climb one entry per staged upload and return to its
// baseline once the GPU passes the value and a frame runs the retire sweep. A
// staging retire path that stops retiring shows up here and nowhere else.
TEST(DeferredDestructionTimeline, StagingBufferDepthClimbsThenRetiresToBaseline)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }

    RunOneFrame(*dev);
    dev->WaitForIdle();
    ASSERT_TRUE(dev->BeginFrame());
    dev->Present();
    dev->WaitForIdle();

    const IDevice::ResourcePoolStats before = dev->GetResourcePoolStats();

    constexpr size_t kUploads = 5;
    constexpr size_t kBufferBytes = 256;
    const std::vector<uint8_t> payload(kBufferBytes, 0xAB);

    std::vector<BufferHandle> targets;
    for (size_t i = 0; i < kUploads; ++i)
    {
        BufferHandle dst = MakeDeviceLocalBuffer(*dev, kBufferBytes);
        ASSERT_TRUE(dst.IsValid());
        targets.push_back(dst);
        dev->UpdateBuffer(dst, 0, kBufferBytes, payload.data());
    }

    const IDevice::ResourcePoolStats queued = dev->GetResourcePoolStats();

    // Whether the staging path ran is decided by liveBuffers, never by the
    // counter under test: a staged upload creates a second live buffer per
    // target, a mapped one creates none. Keying the assertion on deferred-
    // StagingBuffers instead would let a broken accessor silently pass.
    // A DeviceLocal buffer always stages: CreateBuffer records
    // VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT alone for it and nothing ever
    // re-reads the allocation's real memory properties, so device class does
    // not enter into it.
    const size_t liveDelta = queued.liveBuffers - before.liveBuffers;
    ASSERT_EQ(liveDelta, 2 * kUploads) << "expected one staging buffer per target";

    EXPECT_EQ(queued.deferredStagingBuffers, before.deferredStagingBuffers + kUploads);

    // Let the GPU pass the transfer timeline value, then run the frame that
    // performs the retire sweep.
    dev->WaitForIdle();
    ASSERT_TRUE(dev->BeginFrame());
    dev->Present();
    dev->WaitForIdle();

    EXPECT_EQ(dev->GetResourcePoolStats().deferredStagingBuffers, before.deferredStagingBuffers);

    for (BufferHandle h : targets)
    {
        dev->DestroyBuffer(h);
    }
    dev->WaitForIdle();
}

// The staging buffer holds the payload, not the payload plus the destination
// offset. The copy reads it from offset 0 and writes the destination at
// `offset`, so bytes below `offset` in a size+offset staging buffer are never
// written and never read — pure host-visible waste, proportional to how far
// into the destination the write lands.
TEST(DeferredDestructionTimeline, UpdateBufferStagingSizeIsPayloadNotOffset)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }

    constexpr size_t kPayloadBytes = 64u * 1024u;
    constexpr size_t kWriteOffset  = 4u * 1024u * 1024u;

    BufferDesc bd{};
    bd.size = kWriteOffset + kPayloadBytes;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage)
               | static_cast<uint32_t>(BufferUsage::TransferDst)
               | static_cast<uint32_t>(BufferUsage::TransferSrc);
    bd.memoryUsage = BufferMemoryUsage::DeviceLocal;
    bd.debugName = "StagingSize.Dst";
    const BufferHandle dst = dev->CreateBuffer(bd);
    ASSERT_TRUE(dst.IsValid());

    std::vector<uint8_t> payload(kPayloadBytes);
    for (size_t i = 0; i < payload.size(); ++i)
    {
        payload[i] = static_cast<uint8_t>(i * 31u + 7u);
    }

    const IDevice::ResourcePoolStats before = dev->GetResourcePoolStats();
    const size_t bytesBefore = dev->DebugGetBufferBytes();

    dev->UpdateBuffer(dst, kWriteOffset, kPayloadBytes, payload.data());

    const IDevice::ResourcePoolStats queued = dev->GetResourcePoolStats();
    // Path arm: the staged branch ran, so the size arm below is measuring a
    // staging allocation rather than a mapped write that allocated nothing.
    ASSERT_EQ(queued.liveBuffers, before.liveBuffers + 1u) << "no staging buffer was created";
    ASSERT_EQ(queued.deferredStagingBuffers, before.deferredStagingBuffers + 1u);

    // Size arm. VmaAllocationInfo::size is padded to allocation alignment, so
    // this is a band rather than an equality; the offset-sized allocation
    // overshoots it by ~64x.
    const size_t stagingBytes = dev->DebugGetBufferBytes() - bytesBefore;
    EXPECT_LT(stagingBytes, 2u * kPayloadBytes)
        << "staging allocation is sized by the destination offset, not the payload";

    // Contents arm: the payload has to land at `offset` in the destination, so
    // a smaller staging buffer cannot be paying for itself with a truncated or
    // misplaced copy.
    dev->WaitForIdle();
    const BufferHandle readback = dev->CreateReadbackBuffer(kPayloadBytes, "StagingSize.Read");
    ASSERT_TRUE(readback.IsValid());
    auto cl = dev->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(cl != nullptr);
    cl->Begin();
    cl->CopyBuffer(dst, readback, kPayloadBytes, kWriteOffset, 0);
    cl->End();
    {
        std::vector<CommandList*> lists{cl.get()};
        dev->ExecuteCommandLists(lists);
        dev->WaitForIdle();
    }
    const void* mapped = dev->MapBuffer(readback);
    ASSERT_NE(mapped, nullptr);
    EXPECT_EQ(std::memcmp(mapped, payload.data(), kPayloadBytes), 0)
        << "the payload did not land at the destination offset";
    dev->UnmapBuffer(readback);

    dev->DestroyBuffer(readback);
    dev->DestroyBuffer(dst);
    dev->WaitForIdle();
}

namespace
{
// MoltenVK removes each destroyed VkBuffer by scanning live-buffer vectors in
// MVKDevice::removeBuffer and MVKDeviceMemory::removeBuffer, so vkDestroyBuffer
// scales with the live batch size and masks engine drain complexity.
bool IsMoltenVkDriver(const IDevice& dev)
{
    const auto* vulkan = dynamic_cast<const VulkanDevice*>(&dev);
    if (!vulkan || vulkan->GetVkPhysicalDevice() == VK_NULL_HANDLE)
        return false;
    VkPhysicalDeviceDriverProperties driverProperties{};
    driverProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
    VkPhysicalDeviceProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = &driverProperties;
    vkGetPhysicalDeviceProperties2(vulkan->GetVkPhysicalDevice(), &properties);
    return driverProperties.driverID == VK_DRIVER_ID_MOLTENVK;
}

// Creates `count` buffers, destroys all of them in one frame and returns the
// wall time of the frames that retire them. Returns no value when a create
// fails or the retire does not finish in kMaxRetireFrames.
std::optional<std::chrono::duration<double>> TimeBufferDestroyDrain(IDevice& dev, size_t count)
{
    constexpr int kMaxRetireFrames = 16;
    const size_t deferredBefore = dev.GetResourcePoolStats().deferredBuffers;
    std::vector<BufferHandle> buffers;
    buffers.reserve(count);
    for (size_t i = 0; i < count; ++i)
    {
        const BufferHandle buffer = MakeBuffer(dev);
        if (!buffer.IsValid())
            return std::nullopt;
        buffers.push_back(buffer);
    }
    for (BufferHandle buffer : buffers)
        dev.DestroyBuffer(buffer);

    const auto start = std::chrono::steady_clock::now();
    for (int frame = 0; frame < kMaxRetireFrames; ++frame)
    {
        RunOneFrame(dev);
        if (dev.GetResourcePoolStats().deferredBuffers <= deferredBefore)
            return std::chrono::steady_clock::now() - start;
    }
    return std::nullopt;
}
} // namespace

// The deferred destroy drain is linear in the number of retired buffers. Each retire
// holds the resource tracking mutex that CreateBuffer also takes, so a quadratic
// drain stalls every thread that creates a buffer.
TEST(DeferredDestructionTimeline, BufferDestroyDrainIsLinearInBatchSize)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }
    if (IsMoltenVkDriver(*dev))
    {
        GTEST_SKIP() << "MoltenVK vkDestroyBuffer scans live-buffer vectors in O(N), masking engine drain scaling";
    }
    RunOneFrame(*dev);
    dev->WaitForIdle();

    // A linear drain grows 4x from the small batch to the large one; a quadratic
    // drain grows 16x. The bound sits between them, far from both.
    constexpr size_t kSmallBatch = 8000;
    constexpr size_t kLargeBatch = 4 * kSmallBatch;
    constexpr double kMaxGrowth = 8.0;
    constexpr int kRunsPerBatch = 2;

    // Best of interleaved runs per batch size absorbs scheduling noise.
    double smallSeconds = std::numeric_limits<double>::max();
    double largeSeconds = std::numeric_limits<double>::max();
    for (int run = 0; run < kRunsPerBatch; ++run)
    {
        const auto small = TimeBufferDestroyDrain(*dev, kSmallBatch);
        ASSERT_TRUE(small.has_value()) << "the small batch did not create or retire";
        const auto large = TimeBufferDestroyDrain(*dev, kLargeBatch);
        ASSERT_TRUE(large.has_value()) << "the large batch did not create or retire";
        smallSeconds = std::min(smallSeconds, small->count());
        largeSeconds = std::min(largeSeconds, large->count());
    }

    constexpr double kMicrosecondsPerSecond = 1.0e6;
    RecordProperty("smallBatchDrainMicroseconds", static_cast<int>(smallSeconds * kMicrosecondsPerSecond));
    RecordProperty("largeBatchDrainMicroseconds", static_cast<int>(largeSeconds * kMicrosecondsPerSecond));
    const double growth = largeSeconds / smallSeconds;
    EXPECT_LT(growth, kMaxGrowth) << "a 4x larger destroy batch drained " << growth << "x slower ("
                                  << smallSeconds << " s for " << kSmallBatch << " buffers, " << largeSeconds
                                  << " s for " << kLargeBatch << ")";
    dev->WaitForIdle();
}

// The byte readers are running totals of the allocator's buffer and image bytes. A create adds
// its allocation's size, and the retire of its destroy subtracts exactly that size, also when
// other allocations of other sizes stay live.
TEST(DeferredDestructionTimeline, ByteTotalsDropByWhatEachRetiredResourceAdded)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }
    RunOneFrame(*dev);
    dev->WaitForIdle();

    constexpr std::array<size_t, 3> kBufferSizes{256u, 64u * 1024u, 1024u * 1024u};
    constexpr std::array<uint32_t, 2> kTextureSides{4u, 256u};
    constexpr size_t kBytesPerTexel = 4u;

    const size_t bufferBytesBefore = dev->DebugGetBufferBytes();
    const size_t textureBytesBefore = dev->DebugGetTextureBytes();
    const size_t bufferCountBefore = dev->DebugGetBufferRegistryCount();
    const size_t imageCountBefore = dev->DebugGetImageRegistryCount();

    std::vector<BufferHandle> buffers;
    std::vector<size_t> bufferBytesAdded;
    for (const size_t size : kBufferSizes)
    {
        const size_t start = dev->DebugGetBufferBytes();
        buffers.push_back(MakeDeviceLocalBuffer(*dev, size));
        ASSERT_TRUE(buffers.back().IsValid());
        bufferBytesAdded.push_back(dev->DebugGetBufferBytes() - start);
        EXPECT_GE(bufferBytesAdded.back(), size) << "a " << size << " B buffer added less than its size";
    }

    std::vector<TextureHandle> textures;
    for (const uint32_t side : kTextureSides)
    {
        TextureDesc td{};
        td.width = side;
        td.height = side;
        td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
        const size_t start = dev->DebugGetTextureBytes();
        textures.push_back(dev->CreateTexture(td));
        ASSERT_TRUE(textures.back().IsValid());
        const size_t added = dev->DebugGetTextureBytes() - start;
        EXPECT_GE(added, static_cast<size_t>(side) * side * kBytesPerTexel)
            << "a " << side << "x" << side << " texture added less than its texels";
    }
    EXPECT_EQ(dev->DebugGetBufferRegistryCount(), bufferCountBefore + kBufferSizes.size());
    EXPECT_EQ(dev->DebugGetImageRegistryCount(), imageCountBefore + kTextureSides.size());

    // The middle buffer goes first: the total drops by what that buffer added, not by another's size.
    const IDevice::ResourcePoolStats baseline = dev->GetResourcePoolStats();
    dev->DestroyBuffer(buffers[1]);
    ASSERT_TRUE(RetireDeferredDestroys(*dev, baseline)) << "the destroy did not retire";
    EXPECT_EQ(dev->DebugGetBufferBytes(), bufferBytesBefore + bufferBytesAdded[0] + bufferBytesAdded[2]);
    EXPECT_EQ(dev->DebugGetBufferRegistryCount(), bufferCountBefore + kBufferSizes.size() - 1);
    EXPECT_EQ(dev->DebugGetImageRegistryCount(), imageCountBefore + kTextureSides.size());

    dev->DestroyBuffer(buffers[0]);
    dev->DestroyBuffer(buffers[2]);
    for (const TextureHandle texture : textures)
        dev->DestroyTexture(texture);
    ASSERT_TRUE(RetireDeferredDestroys(*dev, baseline)) << "the destroys did not retire";
    EXPECT_EQ(dev->DebugGetBufferBytes(), bufferBytesBefore);
    EXPECT_EQ(dev->DebugGetTextureBytes(), textureBytesBefore);
    EXPECT_EQ(dev->DebugGetBufferRegistryCount(), bufferCountBefore);
    EXPECT_EQ(dev->DebugGetImageRegistryCount(), imageCountBefore);
    dev->WaitForIdle();
}

// A texture whose image view fails to create frees its image, so it leaves the image count and
// the image bytes as they were.
TEST(DeferredDestructionTimeline, FailedImageViewLeavesNoImageInTheTotals)
{
    constexpr const char* kFailingName = "FailedImageViewTexture";
    const Tests::ScopedEnvVar failView("GE_VK_FORCE_IMAGE_VIEW_FAILURE", kFailingName);
    auto dev = MakeHeadlessDevice();
    if (!dev)
    {
        GTEST_SKIP() << "no Vulkan device available";
    }
    const size_t imageCountBefore = dev->DebugGetImageRegistryCount();
    const size_t textureBytesBefore = dev->DebugGetTextureBytes();

    TextureDesc td{};
    td.width = 64;
    td.height = 64;
    td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    td.debugName = kFailingName;
    EXPECT_FALSE(dev->CreateTexture(td).IsValid());
    EXPECT_EQ(dev->DebugGetImageRegistryCount(), imageCountBefore);
    EXPECT_EQ(dev->DebugGetTextureBytes(), textureBytesBefore);
}
