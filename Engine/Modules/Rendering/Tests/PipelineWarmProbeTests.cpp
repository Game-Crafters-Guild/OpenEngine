// IDevice::TryGetWarmGraphicsPipeline — the non-building cache probe the
// render-graph record path uses so a cold (pipeline, pass format) pair costs a
// skipped draw instead of a backend shader compile on the record thread — and
// IDevice::Request*Pipeline, which hands that build to the device's dispatcher
// and builds each pipeline once.
#include <gtest/gtest.h>

#include "Rendering/Common/Utils.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/FramePipelineWork.h"
#include "Rendering/Core/Pipeline/PipelineCache.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "TestUtils.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{
std::unique_ptr<IDevice> CreateHeadlessDevice(DeviceDesc& outDesc)
{
    // Headless: no swapchain render pass, so dynamic rendering is required for
    // graphics pipeline creation (same setup as PipelineLayoutDedupTests).
    outDesc = DeviceDesc{};
    outDesc.preferredAPI = GraphicsAPI::Vulkan;
    outDesc.enableDynamicRendering = true;
    auto dev = DeviceFactory::CreateDevice(outDesc);
    if (!dev || !dev->Initialize(outDesc))
        return nullptr;
    return dev;
}

// Interned graphics pipeline over the stock triangle shaders, with one UBO at
// set 0 / binding 0.
bool InternTriangle(IDevice& dev, GraphicsPipelineId& outId)
{
    std::vector<uint8_t> vs = Utils::LoadShaderFile("triangle.vert.spv");
    std::vector<uint8_t> fs = Utils::LoadShaderFile("triangle.frag.spv");
    if (vs.empty() || fs.empty())
        return false;

    DescriptorSetLayoutDesc set0{};
    DescriptorBinding b0{};
    b0.binding = 0;
    b0.type = DescriptorType::UniformBuffer;
    b0.count = 1;
    b0.shaderStages = kShaderStageVertex;
    set0.bindings.push_back(b0);

    GraphicsPipelineDesc gd{};
    gd.DebugName = "WarmProbeTriangle";
    gd.VertexShader = std::make_shared<std::vector<uint8_t>>(std::move(vs));
    gd.PixelShader = std::make_shared<std::vector<uint8_t>>(std::move(fs));
    gd.DescriptorSetLayouts = {dev.InternDescriptorSetLayout(set0)};
    gd.ColorBlend.attachments.resize(1);

    outId = dev.InternGraphicsPipeline(gd);
    return outId.IsValid();
}

// Interned compute pipeline over the stock minimal kernel (one storage buffer at
// set 0 / binding 0).
ComputePipelineId InternMinimalCompute(IDevice& dev)
{
    std::vector<uint8_t> cs = Utils::LoadShaderFile("minimal_test.comp.spv");
    if (cs.empty())
        return {};
    DescriptorSetLayoutDesc set0{};
    DescriptorBinding b0{};
    b0.binding = 0;
    b0.type = DescriptorType::StorageBuffer;
    b0.count = 1;
    b0.shaderStages = kShaderStageCompute;
    set0.bindings.push_back(b0);

    ComputePipelineDesc cd{};
    cd.DebugName = "WarmProbeCompute";
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(cs));
    cd.DescriptorSetLayouts = {dev.InternDescriptorSetLayout(set0)};
    return dev.InternComputePipeline(cd);
}

// Second graphics shader pair with distinct SPIR-V content for reload-change checks.
bool InternFullscreenSolid(IDevice& dev, GraphicsPipelineId& outId)
{
    std::vector<uint8_t> vs = Utils::LoadShaderFile("fullscreen_noinput.vert.spv");
    std::vector<uint8_t> fs = Utils::LoadShaderFile("solidcolor.frag.spv");
    if (vs.empty() || fs.empty())
        return false;

    GraphicsPipelineDesc gd{};
    gd.DebugName = "WarmProbeFullscreenSolid";
    gd.VertexShader = std::make_shared<std::vector<uint8_t>>(std::move(vs));
    gd.PixelShader = std::make_shared<std::vector<uint8_t>>(std::move(fs));
    gd.DescriptorSetLayouts = {dev.InternDescriptorSetLayout(DescriptorSetLayoutDesc{})};
    gd.ColorBlend.attachments.resize(1);

    outId = dev.InternGraphicsPipeline(gd);
    return outId.IsValid();
}

// Second compute shader with distinct SPIR-V content for reload-change checks.
ComputePipelineId InternPushConstantCompute(IDevice& dev)
{
    std::vector<uint8_t> cs = Utils::LoadShaderFile("pc_compute.comp.spv");
    if (cs.empty())
        return {};

    ComputePipelineDesc cd{};
    cd.DebugName = "WarmProbePushConstantCompute";
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(cs));
    cd.PushConstants.Size = 64;
    cd.PushConstants.StageMask = kShaderStageCompute;
    return dev.InternComputePipeline(cd);
}

// Stands in for the engine's worker dispatcher: keeps every build job until the
// test runs it, so "not built on the calling thread" is observable.
struct HeldBuilds
{
    std::vector<std::function<void()>> Jobs;

    void Install(IDevice& dev)
    {
        dev.SetPipelineBuildDispatcher(
            {.Dispatch = [this](std::function<void()> job, PipelineBuildPriority, std::string_view) { Jobs.push_back(std::move(job)); }});
    }
    void RunAll()
    {
        std::vector<std::function<void()>> jobs = std::move(Jobs);
        Jobs.clear();
        for (std::function<void()>& job : jobs)
            job();
    }
};

// Stands in for the engine's job workers: one thread runs each Blocking job as
// it comes, and the other jobs are held until the test takes them. Every thread but
// that worker may wait for a build.
class WorkerBuilds
{
  public:
    explicit WorkerBuilds(IDevice& dev) : m_Device(dev), m_Worker([this] { RunUntilStopped(); })
    {
        m_Device.SetPipelineBuildDispatcher(
            {.Dispatch = [this](std::function<void()> job, PipelineBuildPriority priority, std::string_view)
             { Push(std::move(job), priority); },
             .CallerMayWait = [this] { return std::this_thread::get_id() != m_Worker.get_id(); }});
    }
    ~WorkerBuilds()
    {
        m_Device.SetPipelineBuildDispatcher({});
        {
            std::lock_guard lock(m_Mutex);
            m_Stop = true;
        }
        m_Ready.notify_one();
        m_Worker.join();
    }
    uint32_t BlockingJobsRun()
    {
        std::lock_guard lock(m_Mutex);
        return m_BlockingJobsRun;
    }
    std::vector<std::function<void()>> TakeLoadJobs()
    {
        std::lock_guard lock(m_Mutex);
        return std::exchange(m_LoadJobs, {});
    }
    // Runs `work` as a job on the worker thread and waits for it to end.
    void RunOnWorker(std::function<void()> work)
    {
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> ended = done->get_future();
        Push(
            [work = std::move(work), done]
            {
                work();
                done->set_value();
            },
            PipelineBuildPriority::Blocking);
        ended.wait();
    }
    // The next Blocking job runs at once on the thread that dispatches it, and
    // then `after` runs on that thread.
    void RunNextBlockingJobOnTheCaller(std::function<void()> after)
    {
        std::lock_guard lock(m_Mutex);
        m_AfterJobOnTheCaller = std::move(after);
    }

  private:
    void Push(std::function<void()> job, PipelineBuildPriority priority)
    {
        std::unique_lock lock(m_Mutex);
        if (priority != PipelineBuildPriority::Blocking)
        {
            m_LoadJobs.push_back(std::move(job));
            return;
        }
        if (m_AfterJobOnTheCaller)
        {
            std::function<void()> after = std::exchange(m_AfterJobOnTheCaller, nullptr);
            ++m_BlockingJobsRun;
            lock.unlock();
            job();
            after();
            return;
        }
        m_Queue.push_back(std::move(job));
        m_Ready.notify_one();
    }
    void RunUntilStopped()
    {
        std::unique_lock lock(m_Mutex);
        for (;;)
        {
            m_Ready.wait(lock, [this] { return m_Stop || !m_Queue.empty(); });
            if (m_Queue.empty())
                return;
            std::function<void()> job = std::move(m_Queue.front());
            m_Queue.pop_front();
            ++m_BlockingJobsRun;
            lock.unlock();
            job();
            job = nullptr;
            lock.lock();
        }
    }

    IDevice& m_Device;
    std::mutex m_Mutex;
    std::condition_variable m_Ready;
    std::deque<std::function<void()>> m_Queue;
    std::vector<std::function<void()>> m_LoadJobs;
    std::function<void()> m_AfterJobOnTheCaller;
    uint32_t m_BlockingJobsRun = 0;
    bool m_Stop = false;
    std::thread m_Worker;
};

PipelineFormatKey MakeFormatKey(TextureFormat color, uint8_t samples)
{
    PipelineFormatKey fk{};
    fk.ColorCount = 1;
    fk.ColorFormats[0] = color;
    fk.RasterizationSamples = samples;
    return fk;
}
} // namespace

TEST(PipelineWarmProbe, ColdUntilBuiltThenWarmForThatFormatKeyOnly)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";

    GraphicsPipelineId id{};
    ASSERT_TRUE(InternTriangle(*dev, id));

    const PipelineFormatKey fk = MakeFormatKey(TextureFormat::BGRA8_UNORM, 1);
    const PipelineFormatKey otherFk = MakeFormatKey(TextureFormat::R16G16B16A16_FLOAT, 1);

    // Nothing built yet: the probe must report cold and must NOT build.
    EXPECT_FALSE(dev->TryGetWarmGraphicsPipeline(id, fk).IsValid());
    EXPECT_FALSE(dev->TryGetWarmGraphicsPipeline(id, fk).IsValid())
        << "the probe built a pipeline as a side effect";

    const PipelineHandle built = dev->GetOrCreateGraphicsPipeline(id, fk);
    ASSERT_TRUE(built.IsValid()) << dev->GetLastGraphicsPipelineFailure();

    // Now warm, and the probe returns the very handle the cache holds.
    const PipelineHandle probed = dev->TryGetWarmGraphicsPipeline(id, fk);
    EXPECT_TRUE(probed.IsValid());
    EXPECT_EQ(probed, built);

    // Warmth is per (id, formatKey): a pass with different attachment formats
    // is still cold, which is exactly what makes the record path request a
    // separate warm for it rather than binding the wrong pipeline.
    EXPECT_FALSE(dev->TryGetWarmGraphicsPipeline(id, otherFk).IsValid());
}

TEST(PipelineWarmProbe, PrewarmMakesTheProbeWarm)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";

    GraphicsPipelineId id{};
    ASSERT_TRUE(InternTriangle(*dev, id));

    const PipelineFormatKey fk = MakeFormatKey(TextureFormat::BGRA8_UNORM, 1);
    EXPECT_FALSE(dev->TryGetWarmGraphicsPipeline(id, fk).IsValid());

    // This is the hand-off the record path performs on a cold probe: the build
    // runs on a worker, and the next frame's probe finds it warm.
    const PipelineFormatKey keys[] = {fk};
    EXPECT_EQ(dev->PrewarmGraphicsPipeline(id, keys), 1u);
    EXPECT_TRUE(dev->TryGetWarmGraphicsPipeline(id, fk).IsValid());

    // Already warm: a second prewarm creates nothing.
    EXPECT_EQ(dev->PrewarmGraphicsPipeline(id, keys), 0u);
}

TEST(PipelineWarmProbe, InvalidIdIsCold)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";

    EXPECT_FALSE(dev->TryGetWarmGraphicsPipeline(GraphicsPipelineId{},
                                                 MakeFormatKey(TextureFormat::BGRA8_UNORM, 1))
                     .IsValid());
}

TEST(PipelineBuildRequest, RequestedPipelineIsNotBuiltOnTheCallerAndIsWarmOnceItsBuildRuns)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    HeldBuilds held;
    held.Install(*dev);
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";

    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    EXPECT_FALSE(dev->TryGetWarmComputePipeline(id).IsValid()) << "the request built on the calling thread";
    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    EXPECT_EQ(held.Jobs.size(), 1u) << "a second request of a pending pipeline queued a second build";

    held.RunAll();
    EXPECT_TRUE(dev->TryGetWarmComputePipeline(id).IsValid());
    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Warm);
    EXPECT_TRUE(held.Jobs.empty());
}

TEST(PipelineBuildRequest, FirstUseOnAThreadThatMayWaitIsBuiltByAWorker)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    const ComputePipelineId computeId = InternMinimalCompute(*dev);
    ASSERT_TRUE(computeId.IsValid()) << "minimal_test.comp.spv missing";
    GraphicsPipelineId graphicsId{};
    ASSERT_TRUE(InternTriangle(*dev, graphicsId)) << "triangle shaders missing";
    const PipelineFormatKey fk = MakeFormatKey(TextureFormat::BGRA8_UNORM, 1);
    WorkerBuilds workers(*dev);

    const PipelineHandle compute = dev->GetOrCreateComputePipeline(computeId);
    const PipelineHandle graphics = dev->GetOrCreateGraphicsPipeline(graphicsId, fk);
    ASSERT_TRUE(compute.IsValid());
    ASSERT_TRUE(graphics.IsValid());
    EXPECT_EQ(workers.BlockingJobsRun(), 2u) << "a first use built its pipeline on the calling thread";
    EXPECT_EQ(dev->TryGetWarmComputePipeline(computeId), compute);
    EXPECT_EQ(dev->TryGetWarmGraphicsPipeline(graphicsId, fk), graphics);
}

TEST(PipelineBuildRequest, AWaitOfTheFrameThreadIsCountedUnderItsPipelinesName)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    const ComputePipelineId waited = InternMinimalCompute(*dev);
    ASSERT_TRUE(waited.IsValid()) << "minimal_test.comp.spv missing";
    const ComputePipelineId elsewhere = InternPushConstantCompute(*dev);
    ASSERT_TRUE(elsewhere.IsValid()) << "pc_compute.comp.spv missing";
    WorkerBuilds workers(*dev);
    FramePipelineWork::SetFrameThread();
    const uint64_t before = FramePipelineWork::Read().Builds;

    std::async(std::launch::async, [&] { dev->GetOrCreateComputePipeline(elsewhere); }).wait();
    ASSERT_EQ(workers.BlockingJobsRun(), 1u) << "positive control: the other thread waited for a build";
    EXPECT_EQ(FramePipelineWork::Read().Builds, before) << "a wait of another thread was counted";

    ASSERT_TRUE(dev->GetOrCreateComputePipeline(waited).IsValid());
    const FramePipelineWork::Counts counts = FramePipelineWork::Read();
    ASSERT_EQ(counts.Builds, before + 1);
    EXPECT_EQ(counts.RecentBuilds.back().Pipeline, "WarmProbeCompute");
    EXPECT_EQ(counts.RecentBuilds.back().Pass, "") << "no pass records";
    EXPECT_EQ(counts.RecentBuilds.back().Kind, FramePipelineWork::BuildKind::Waited);

    ASSERT_TRUE(dev->GetOrCreateComputePipeline(waited).IsValid());
    EXPECT_EQ(FramePipelineWork::Read().Builds, before + 1) << "a warm pipeline was counted as a wait";
}

// A job worker that records a pass may not wait, so it builds a miss itself. The frame waits for that worker.
TEST(PipelineBuildRequest, ABuildThatARecordWorkerRunsItselfIsCountedUnderItsPass)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    const ComputePipelineId recorded = InternMinimalCompute(*dev);
    ASSERT_TRUE(recorded.IsValid()) << "minimal_test.comp.spv missing";
    const ComputePipelineId elsewhere = InternPushConstantCompute(*dev);
    ASSERT_TRUE(elsewhere.IsValid()) << "pc_compute.comp.spv missing";
    WorkerBuilds workers(*dev);
    const uint64_t before = FramePipelineWork::Read().Builds;

    workers.RunOnWorker([&] { dev->GetOrCreateComputePipeline(elsewhere); });
    ASSERT_TRUE(dev->TryGetWarmComputePipeline(elsewhere).IsValid()) << "positive control: the worker built it";
    EXPECT_EQ(FramePipelineWork::Read().Builds, before) << "a build outside a record was counted";

    workers.RunOnWorker(
        [&]
        {
            const FramePipelineWork::PassScope pass("Fog");
            dev->GetOrCreateComputePipeline(recorded);
            dev->GetOrCreateComputePipeline(recorded);
        });
    const FramePipelineWork::Counts counts = FramePipelineWork::Read();
    ASSERT_EQ(counts.Builds, before + 1) << "one build, and one warm lookup";
    EXPECT_EQ(counts.RecentBuilds.back().Pass, "Fog");
    EXPECT_EQ(counts.RecentBuilds.back().Pipeline, "WarmProbeCompute");
    EXPECT_EQ(counts.RecentBuilds.back().Kind, FramePipelineWork::BuildKind::RanItself);
}

// A pipeline that a frame may need is asked for at Background priority: no lookup counts it, so no load waits for
// it. The first Load request dispatches it again ahead of the queue, and the key still builds once.
TEST(PipelineBuildRequest, ALoadRequestMovesABackgroundBuildAheadAndThePipelineBuildsOnce)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";
    std::vector<std::function<void()>> jobs;
    std::vector<PipelineBuildPriority> priorities;
    std::vector<std::string> names;
    dev->SetPipelineBuildDispatcher(
        {.Dispatch = [&](std::function<void()> job, PipelineBuildPriority priority, std::string_view pipeline)
         {
             jobs.push_back(std::move(job));
             priorities.push_back(priority);
             names.emplace_back(pipeline);
         }});

    const uint64_t lookups = dev->GetBuildingPipelineLookupCount();
    EXPECT_EQ(dev->RequestComputePipeline(id, PipelineBuildPriority::Background), PipelineBuildState::Pending);
    EXPECT_EQ(dev->RequestComputePipeline(id, PipelineBuildPriority::Background), PipelineBuildState::Pending);
    EXPECT_EQ(dev->GetBuildingPipelineLookupCount(), lookups) << "a request that skips no draw holds ready-to-show";
    EXPECT_EQ(priorities, std::vector{PipelineBuildPriority::Background});

    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    EXPECT_EQ(dev->RequestComputePipeline(id, PipelineBuildPriority::Background), PipelineBuildState::Pending);
    EXPECT_EQ(dev->GetBuildingPipelineLookupCount(), lookups + 2u);
    ASSERT_EQ(priorities, (std::vector{PipelineBuildPriority::Background, PipelineBuildPriority::Load}));
    EXPECT_EQ(names, std::vector<std::string>(2, "WarmProbeCompute"));

    jobs[1]();
    const PipelineHandle built = dev->TryGetWarmComputePipeline(id);
    ASSERT_TRUE(built.IsValid()) << "the Load job did not build the pipeline";
    const uint64_t inserts = dev->GetPipelineCacheStats().Inserts;
    jobs[0]();
    EXPECT_EQ(dev->GetPipelineCacheStats().Inserts, inserts) << "the Background job built the pipeline again";
    EXPECT_EQ(dev->TryGetWarmComputePipeline(id), built);
    dev->SetPipelineBuildDispatcher({});
}

TEST(PipelineBuildRequest, FirstUseWaitsForAQueuedBuildAndDoesNotBuildItInline)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";
    WorkerBuilds workers(*dev);

    // The Load job stays queued behind other load work; the first use must not
    // wait for it, nor build the pipeline itself.
    ASSERT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    const PipelineHandle built = dev->GetOrCreateComputePipeline(id);
    ASSERT_TRUE(built.IsValid());
    EXPECT_EQ(workers.BlockingJobsRun(), 1u) << "the first use built the queued pipeline on the calling thread";

    for (std::function<void()>& job : workers.TakeLoadJobs())
        job();
    EXPECT_EQ(dev->TryGetWarmComputePipeline(id), built) << "the queued Load job built the pipeline a second time";
}

TEST(PipelineBuildRequest, FirstUseWaitsOutASlowWorkerBuildWhileOtherBuildsEnd)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";
    GraphicsPipelineId otherId{};
    ASSERT_TRUE(InternTriangle(*dev, otherId)) << "triangle shaders missing";
    // The worker is slow: it holds each Blocking job until the test releases it. Load jobs of other keys end at
    // once. The six other builds can end before the waiting thread enters WaitForBuildEnd, so a pass checks
    // what the wait returns, not that a wake from another key's build reached the waiting thread.
    std::mutex mutex;
    std::vector<std::function<void()>> heldJobs;
    uint32_t blockingJobs = 0;
    bool released = false;
    std::promise<void> firstBlockingJob;
    std::future<void> blockingJobDispatched = firstBlockingJob.get_future();
    dev->SetPipelineBuildDispatcher({.Dispatch =
                                         [&](std::function<void()> job, PipelineBuildPriority priority, std::string_view)
                                     {
                                         std::unique_lock lock(mutex);
                                         if (priority == PipelineBuildPriority::Blocking && ++blockingJobs == 1)
                                             firstBlockingJob.set_value();
                                         if (priority == PipelineBuildPriority::Blocking && !released)
                                         {
                                             heldJobs.push_back(std::move(job));
                                             return;
                                         }
                                         lock.unlock();
                                         job();
                                     },
                                     .CallerMayWait = [] { return true; }});

    std::future<PipelineHandle> firstUse =
        std::async(std::launch::async, [&] { return dev->GetOrCreateComputePipeline(id); });
    blockingJobDispatched.wait();
    for (TextureFormat color : {TextureFormat::BGRA8_UNORM, TextureFormat::R16G16B16A16_FLOAT})
        for (uint8_t samples : {uint8_t{1}, uint8_t{2}, uint8_t{4}})
            dev->RequestGraphicsPipeline(otherId, MakeFormatKey(color, samples));
    EXPECT_FALSE(dev->TryGetWarmComputePipeline(id).IsValid()) << "the waiting thread built the pipeline itself";

    std::vector<std::function<void()>> jobs;
    {
        std::lock_guard lock(mutex);
        released = true;
        jobs = std::exchange(heldJobs, {});
    }
    for (std::function<void()>& job : jobs)
        job();
    const PipelineHandle built = firstUse.get();
    dev->SetPipelineBuildDispatcher({});
    ASSERT_TRUE(built.IsValid());
    EXPECT_EQ(blockingJobs, 1u) << "the waiting thread queued its build again while the worker was slow";
    EXPECT_EQ(dev->TryGetWarmComputePipeline(id), built);
}

TEST(PipelineBuildRequest, GetOrCreateOnAThreadThatMayNotWaitTakesAQueuedBuildOver)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    HeldBuilds held;
    held.Install(*dev);
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";

    ASSERT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    const PipelineHandle built = dev->GetOrCreateComputePipeline(id);
    ASSERT_TRUE(built.IsValid());

    // A second build would replace the cached handle, leaking the first (or
    // freeing one a frame has bound).
    held.RunAll();
    EXPECT_EQ(dev->TryGetWarmComputePipeline(id), built) << "the queued job built the pipeline a second time";
}

TEST(PipelineBuildRequest, APipelineThatAnotherThreadBuiltAfterTheLookupIsNotBuiltAgain)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";
    // The device calls CallerMayWait after its lookup missed and before it claims the build. The other thread's
    // build starts and ends there, as when two record workers use a new pipeline at the same time.
    std::function<void()> buildOnTheOtherThread;
    dev->SetPipelineBuildDispatcher({.Dispatch = [](std::function<void()> job, PipelineBuildPriority, std::string_view) { job(); },
                                     .CallerMayWait =
                                         [&]
                                     {
                                         if (std::function<void()> build = std::exchange(buildOnTheOtherThread, nullptr))
                                             build();
                                         return false;
                                     }});
    PipelineHandle first{};
    buildOnTheOtherThread = [&]
    { first = std::async(std::launch::async, [&] { return dev->GetOrCreateComputePipeline(id); }).get(); };

    const PipelineHandle second = dev->GetOrCreateComputePipeline(id);
    dev->SetPipelineBuildDispatcher({});
    ASSERT_TRUE(first.IsValid());
    // A second build replaces the cached handle: the first pipeline leaks, and a kept draw plan still holds it.
    EXPECT_EQ(second, first) << "the pipeline was built a second time";
    EXPECT_EQ(dev->TryGetWarmComputePipeline(id), first);
}

TEST(PipelineBuildRequest, ALoadBuildQueuedBeforeTheFirstUseWaitsGetsABlockingJob)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";
    WorkerBuilds workers(*dev);

    // Before the first use waits, its build ends, an invalidation drops the
    // pipeline and another caller queues a Load build of the same key.
    workers.RunNextBlockingJobOnTheCaller(
        [&]
        {
            dev->GetMutablePipelineCache().ClearConcreteOnly();
            EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
        });
    const PipelineHandle built = dev->GetOrCreateComputePipeline(id);
    ASSERT_TRUE(built.IsValid());
    EXPECT_EQ(workers.BlockingJobsRun(), 2u) << "the queued Load build got no Blocking job";
    EXPECT_EQ(dev->TryGetWarmComputePipeline(id), built);
}

TEST(PipelineBuildRequest, FirstUseOnAThreadThatRunsTheJobsIsBuiltOnThatThread)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";
    WorkerBuilds workers(*dev);

    // A wait there would hold the worker that its own build needs.
    PipelineHandle built;
    workers.RunOnWorker([&] { built = dev->GetOrCreateComputePipeline(id); });
    ASSERT_TRUE(built.IsValid());
    EXPECT_EQ(workers.BlockingJobsRun(), 1u) << "the worker dispatched a Blocking job for its own first use";
    EXPECT_EQ(dev->TryGetWarmComputePipeline(id), built);
}

TEST(PipelineBuildRequest, FailedBuildIsNotRequestedAgainUntilTheCacheIsInvalidated)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    HeldBuilds held;
    held.Install(*dev);
    // An id with no interned desc: its build fails on the worker.
    const ComputePipelineId id{std::numeric_limits<uint32_t>::max()};

    ASSERT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    held.RunAll();
    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Failed);
    EXPECT_TRUE(held.Jobs.empty()) << "a failed pipeline was queued again";

    // A device rebuild invalidates the cache: what failed may build now, so it is asked for again.
    dev->GetMutablePipelineCache().ClearConcreteOnly();
    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    EXPECT_EQ(held.Jobs.size(), 1u);
}

TEST(PipelineBuildRequest, FailedBuildIsNotBuiltAgainByTheNextFirstUseOnAThreadThatMayWait)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    // An id with no interned desc: its build fails on the worker.
    const GraphicsPipelineId id{std::numeric_limits<uint32_t>::max()};
    const PipelineFormatKey fk = MakeFormatKey(TextureFormat::BGRA8_UNORM, 1);
    WorkerBuilds workers(*dev);

    ASSERT_FALSE(dev->GetOrCreateGraphicsPipeline(id, fk).IsValid());
    ASSERT_EQ(workers.BlockingJobsRun(), 1u);
    // Every build attempt of this id writes its own failure over this one.
    ASSERT_FALSE(dev->GetOrCreateGraphicsPipeline(GraphicsPipelineId{}, fk).IsValid());
    const std::string invalidIdFailure = dev->GetLastGraphicsPipelineFailure();

    EXPECT_FALSE(dev->GetOrCreateGraphicsPipeline(id, fk).IsValid());
    EXPECT_EQ(workers.BlockingJobsRun(), 1u) << "a worker built the failed pipeline again";
    EXPECT_EQ(dev->GetLastGraphicsPipelineFailure(), invalidIdFailure)
        << "the waiting thread built the failed pipeline again";
}

// A pass that records on a job worker asks for its pipeline in each frame.
TEST(PipelineBuildRequest, FailedBuildIsNotBuiltAgainByAThreadThatRunsTheJobs)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    // An id with no interned desc: its build fails.
    const GraphicsPipelineId id{std::numeric_limits<uint32_t>::max()};
    const PipelineFormatKey fk = MakeFormatKey(TextureFormat::BGRA8_UNORM, 1);
    WorkerBuilds workers(*dev);
    const auto buildsOf = [&](auto ask)
    {
        const uint64_t before = FramePipelineWork::Read().Builds;
        workers.RunOnWorker(
            [&]
            {
                const FramePipelineWork::PassScope pass("Fog");
                ask();
            });
        return FramePipelineWork::Read().Builds - before;
    };

    EXPECT_EQ(buildsOf([&] { EXPECT_FALSE(dev->GetOrCreateGraphicsPipeline(id, fk).IsValid()); }), 1u);
    EXPECT_EQ(buildsOf([&] { EXPECT_FALSE(dev->GetOrCreateGraphicsPipeline(id, fk).IsValid()); }), 0u)
        << "the worker built the failed pipeline again";

    // A device rebuild invalidates the cache: what failed may build now.
    dev->GetMutablePipelineCache().ClearConcreteOnly();
    EXPECT_EQ(buildsOf([&] { dev->GetOrCreateGraphicsPipeline(id, fk); }), 1u);
}

TEST(PipelineBuildRequest, BuildDroppedWithoutRunningIsRequestedAgain)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    HeldBuilds held;
    held.Install(*dev);
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";

    ASSERT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    held.Jobs.clear(); // the dispatcher destroyed the job unrun, as a shutting-down pool does

    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    ASSERT_EQ(held.Jobs.size(), 1u) << "the dropped build left the pipeline pending with nothing building it";
    held.RunAll();
    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Warm);
}

TEST(PipelineBuildRequest, BuildRequestedBeforeAnInvalidationDoesNotPublish)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    HeldBuilds held;
    held.Install(*dev);
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";

    ASSERT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    // Device-rebuild invalidation: the desc survives, every concrete pipeline is forgotten.
    dev->GetMutablePipelineCache().ClearConcreteOnly();
    held.RunAll();
    EXPECT_FALSE(dev->TryGetWarmComputePipeline(id).IsValid())
        << "a build from before the invalidation published into the cleared cache";

    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    held.RunAll();
    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Warm);
}

TEST(PipelineBuildRequest, WorkerBuildOvertakenByAnInvalidationIsBuiltAgainForTheWaitingThread)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";
    // The first job starts after an invalidation, so the cache refuses the pipeline it builds.
    uint32_t jobs = 0;
    dev->SetPipelineBuildDispatcher({.Dispatch =
                                         [&](std::function<void()> job, PipelineBuildPriority, std::string_view)
                                     {
                                         if (jobs++ == 0)
                                             dev->GetMutablePipelineCache().ClearConcreteOnly();
                                         job();
                                     },
                                     .CallerMayWait = [] { return true; }});

    const PipelineHandle built = dev->GetOrCreateComputePipeline(id);
    dev->SetPipelineBuildDispatcher({});
    ASSERT_TRUE(built.IsValid()) << "the waiting thread got no pipeline after the invalidation";
    EXPECT_EQ(jobs, 2u);
    EXPECT_EQ(dev->TryGetWarmComputePipeline(id), built);
}

TEST(PipelineBuildRequest, DeviceShutdownCancelsQueuedBuilds)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    HeldBuilds held;
    held.Install(*dev);
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";

    ASSERT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    const uint64_t insertsBefore = dev->GetPipelineCacheStats().Inserts;
    dev->Shutdown();
    // A job the pool runs after the device's objects are gone must not reach the backend.
    held.RunAll();
    EXPECT_EQ(dev->GetPipelineCacheStats().Inserts, insertsBefore);
}

TEST(PipelineBuildRequest, QueuedBuildOutlivingTheDeviceTouchesNothingOfIt)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    HeldBuilds held;
    held.Install(*dev);
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";

    ASSERT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Pending);
    ASSERT_EQ(held.Jobs.size(), 1u);
    dev->Shutdown();
    dev.reset();
    // A pool whose drain ends before its jobs' captures are destroyed lets the
    // device go first: running the job, then destroying it, must reach nothing
    // the device owned (the ASan preset reports a heap use-after-free otherwise).
    held.RunAll();
    EXPECT_TRUE(held.Jobs.empty());
}

TEST(PipelineBuildRequest, WithoutADispatcherTheBuildRunsInline)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";
    const ComputePipelineId id = InternMinimalCompute(*dev);
    ASSERT_TRUE(id.IsValid()) << "minimal_test.comp.spv missing";

    EXPECT_EQ(dev->RequestComputePipeline(id), PipelineBuildState::Warm);
    EXPECT_TRUE(dev->TryGetWarmComputePipeline(id).IsValid());
}

TEST(PipelineCacheClear, ClearConcreteOnlyKeepsUnpinnedGraphicsAndComputeDescsResolvable)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";

    GraphicsPipelineId graphicsId{};
    ASSERT_TRUE(InternTriangle(*dev, graphicsId)) << "triangle shaders missing";
    const ComputePipelineId computeId = InternMinimalCompute(*dev);
    ASSERT_TRUE(computeId.IsValid()) << "minimal_test.comp.spv missing";

    const PipelineFormatKey fk = MakeFormatKey(TextureFormat::BGRA8_UNORM, 1);
    const PipelineFormatKey otherFk = MakeFormatKey(TextureFormat::R16G16B16A16_FLOAT, 1);

    const PipelineHandle initialGraphics = dev->GetOrCreateGraphicsPipeline(graphicsId, fk);
    ASSERT_TRUE(initialGraphics.IsValid()) << dev->GetLastGraphicsPipelineFailure();
    const PipelineHandle initialCompute = dev->GetOrCreateComputePipeline(computeId);
    ASSERT_TRUE(initialCompute.IsValid());
    ASSERT_EQ(dev->TryGetWarmGraphicsPipeline(graphicsId, fk), initialGraphics);
    ASSERT_EQ(dev->TryGetWarmComputePipeline(computeId), initialCompute);

    const uint64_t invalidationEpochBefore = dev->GetPipelineCache().GetInvalidationEpoch();
    const uint64_t cacheEpochBefore = dev->GetPipelineCache().GetCacheEpoch();

    dev->WaitForIdle();
    dev->GetMutablePipelineCache().ClearConcreteOnly();

    EXPECT_EQ(dev->GetPipelineCache().GetInvalidationEpoch(), invalidationEpochBefore + 1u);
    EXPECT_NE(dev->GetPipelineCache().GetCacheEpoch(), cacheEpochBefore);
    EXPECT_FALSE(dev->TryGetWarmGraphicsPipeline(graphicsId, fk).IsValid());
    EXPECT_FALSE(dev->TryGetWarmComputePipeline(computeId).IsValid());

    const PipelineHandle rebuiltGraphics = dev->GetOrCreateGraphicsPipeline(graphicsId, fk);
    EXPECT_TRUE(rebuiltGraphics.IsValid()) << dev->GetLastGraphicsPipelineFailure();
    EXPECT_EQ(dev->GetLastGraphicsPipelineFailure().find("missing interned"), std::string::npos)
        << dev->GetLastGraphicsPipelineFailure();
    EXPECT_EQ(dev->TryGetWarmGraphicsPipeline(graphicsId, fk), rebuiltGraphics);

    EXPECT_EQ(dev->RequestGraphicsPipeline(graphicsId, otherFk), PipelineBuildState::Warm)
        << dev->GetLastGraphicsPipelineFailure();
    EXPECT_TRUE(dev->TryGetWarmGraphicsPipeline(graphicsId, otherFk).IsValid());

    const PipelineHandle rebuiltCompute = dev->GetOrCreateComputePipeline(computeId);
    EXPECT_TRUE(rebuiltCompute.IsValid());
    EXPECT_EQ(dev->TryGetWarmComputePipeline(computeId), rebuiltCompute);
    EXPECT_EQ(dev->RequestComputePipeline(computeId), PipelineBuildState::Warm);
}

// After a clear, unchanged shader content keeps its interned id and other content interns distinct ids
// and builds fresh pipelines, while the unchanged pipelines still resolve.
TEST(PipelineCacheClear, AfterAClearUnchangedContentKeepsItsIdAndOtherContentInternsNewIds)
{
    DeviceDesc desc{};
    auto dev = CreateHeadlessDevice(desc);
    ASSERT_TRUE(dev) << "headless device unavailable";

    GraphicsPipelineId graphicsV1{};
    ASSERT_TRUE(InternTriangle(*dev, graphicsV1)) << "triangle shaders missing";
    const ComputePipelineId computeV1 = InternMinimalCompute(*dev);
    ASSERT_TRUE(computeV1.IsValid()) << "minimal_test.comp.spv missing";

    const PipelineFormatKey fk = MakeFormatKey(TextureFormat::BGRA8_UNORM, 1);

    const PipelineHandle initialGraphics = dev->GetOrCreateGraphicsPipeline(graphicsV1, fk);
    ASSERT_TRUE(initialGraphics.IsValid()) << dev->GetLastGraphicsPipelineFailure();
    const PipelineHandle initialCompute = dev->GetOrCreateComputePipeline(computeV1);
    ASSERT_TRUE(initialCompute.IsValid());
    ASSERT_EQ(dev->TryGetWarmGraphicsPipeline(graphicsV1, fk), initialGraphics);
    ASSERT_EQ(dev->TryGetWarmComputePipeline(computeV1), initialCompute);

    const uint64_t invEpochBeforeClear = dev->GetPipelineCache().GetInvalidationEpoch();
    const uint64_t cacheEpochBeforeClear = dev->GetPipelineCache().GetCacheEpoch();

    dev->WaitForIdle();
    dev->GetMutablePipelineCache().ClearConcreteOnly();

    EXPECT_EQ(dev->GetPipelineCache().GetInvalidationEpoch(), invEpochBeforeClear + 1u);
    EXPECT_NE(dev->GetPipelineCache().GetCacheEpoch(), cacheEpochBeforeClear);
    EXPECT_FALSE(dev->TryGetWarmGraphicsPipeline(graphicsV1, fk).IsValid());
    EXPECT_FALSE(dev->TryGetWarmComputePipeline(computeV1).IsValid());

    // Re-interning an unchanged shader after a clear reuses its existing interned entry without growing the table.
    const uint32_t graphicsCountBeforeReintern = dev->GetPipelineCache().GetStats().GraphicsPipelineCount;
    GraphicsPipelineId graphicsV1Reinterned{};
    ASSERT_TRUE(InternTriangle(*dev, graphicsV1Reinterned)) << "triangle shaders missing";
    EXPECT_EQ(graphicsV1Reinterned, graphicsV1);
    EXPECT_EQ(dev->GetPipelineCache().GetStats().GraphicsPipelineCount, graphicsCountBeforeReintern);

    GraphicsPipelineId graphicsV2{};
    ASSERT_TRUE(InternFullscreenSolid(*dev, graphicsV2)) << "fullscreen_noinput/solidcolor shaders missing";
    const ComputePipelineId computeV2 = InternPushConstantCompute(*dev);
    ASSERT_TRUE(computeV2.IsValid()) << "pc_compute.comp.spv missing";

    EXPECT_NE(graphicsV2, graphicsV1);
    EXPECT_NE(computeV2, computeV1);

    const PipelineHandle builtV2Graphics = dev->GetOrCreateGraphicsPipeline(graphicsV2, fk);
    EXPECT_TRUE(builtV2Graphics.IsValid()) << dev->GetLastGraphicsPipelineFailure();
    EXPECT_EQ(dev->TryGetWarmGraphicsPipeline(graphicsV2, fk), builtV2Graphics);

    const PipelineHandle builtV2Compute = dev->GetOrCreateComputePipeline(computeV2);
    EXPECT_TRUE(builtV2Compute.IsValid());
    EXPECT_EQ(dev->TryGetWarmComputePipeline(computeV2), builtV2Compute);

    const PipelineHandle rebuiltV1Graphics = dev->GetOrCreateGraphicsPipeline(graphicsV1, fk);
    EXPECT_TRUE(rebuiltV1Graphics.IsValid()) << dev->GetLastGraphicsPipelineFailure();
    EXPECT_EQ(dev->GetLastGraphicsPipelineFailure().find("missing interned"), std::string::npos)
        << dev->GetLastGraphicsPipelineFailure();
    EXPECT_EQ(dev->TryGetWarmGraphicsPipeline(graphicsV1, fk), rebuiltV1Graphics);

    const PipelineHandle rebuiltV1Compute = dev->GetOrCreateComputePipeline(computeV1);
    EXPECT_TRUE(rebuiltV1Compute.IsValid());
    EXPECT_EQ(dev->TryGetWarmComputePipeline(computeV1), rebuiltV1Compute);
}
