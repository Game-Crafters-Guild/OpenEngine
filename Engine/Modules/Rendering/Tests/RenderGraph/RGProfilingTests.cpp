// Stage 2c step 3: per-pass GPU timestamps over the REAL headless device.
// The device-owned query pool resolves results when the device frame slot
// returns; headless (GetFrameIndex pinned at 0, no device pacing) the tests
// drive the pool's BeginFrame themselves after WaitForIdle — legal per the
// QueryPool contract (idle ⊇ fence wait) — giving exactly 1 iteration latency.

#include "LogCapture.h"
#include "Logger/Logger.h"
#include "Rendering/Core/QueryPool.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Tests/RenderGraph/RGTestDevice.h"
#include "Tests/TestUtils.h"
#if defined(RENDERING_HAS_VULKAN)
#include "Vulkan/VulkanQueryPool.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::RenderGraph;
using GameEngine::Rendering::RenderGraph::Test::MakeHeadlessDevice;

namespace
{
TextureDesc ColorDesc()
{
    TextureDesc d;
    d.width = 64;
    d.height = 64;
    d.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    d.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget);
    return d;
}

struct FramePools
{
    RGResourcePool Persistent;
    RGTransientPool Transient;
    RGUploadRing Ring;
    explicit FramePools(IDevice* d) : Persistent(d), Transient(d), Ring(d, 2, 4096) {}
};

// One profiled frame: clear-pass chain named by the caller, plus an optional
// culled orphan. Drives the pool's slot collection after the GPU drains.
void RunFrame(IDevice* dev, RGFrame& frame, uint64_t n, const char* nameA, const char* nameB,
              bool declareCulledOrphan = false)
{
    frame.BeginFrame(n); // resolves the previous iteration's timings
    RGTexture a = frame.CreateTexture("A", ColorDesc());
    RGTexture b = frame.CreateTexture("B", ColorDesc());
    frame.AddPass(nameA, 0, [&](RGPassBuilder& p) { p.AttachColor(0, a, {.Load = RGLoadOp::Clear}); },
                  [](RGContext&) {});
    frame.AddPass(nameB, 0,
                  [&](RGPassBuilder& p)
                  {
                      p.Read(a);
                      p.AttachColor(0, b, {.Load = RGLoadOp::DontCare});
                  },
                  [](RGContext&) {});
    if (declareCulledOrphan)
    {
        RGTexture orphan = frame.CreateTexture("Orphan", ColorDesc());
        frame.AddPass("CulledOrphan", 0, [&](RGPassBuilder& p) { p.AttachColor(0, orphan); },
                      [](RGContext&) {});
    }
    frame.MarkOutput(b);
    frame.Execute();
    dev->WaitForIdle();
    dev->GetQueryPool()->BeginFrame(dev->GetFrameIndex()); // collect + reset the slot
}

// Records one timestamp into a command list that is never submitted, so the query never executes.
// Returns UINT32_MAX when the list or the query cannot be made.
uint32_t RecordTimestampThatNeverExecutes(IDevice* dev, IQueryPool* qp)
{
    auto list = dev->CreateCommandList(IDevice::QueueType::Graphics);
    if (!list)
        return UINT32_MAX;
    list->Begin();
    const uint32_t query = qp->WriteTimestamp(list.get(), TimestampPoint::SpanBegin, "NeverSubmitted");
    list->End();
    return query;
}
} // namespace

// A new pool's queries are not reset. The device frame begins the pool's slot before it records,
// so the fixture begins it once too. No work is pending yet, so no fence wait is owed.
#define RG_REQUIRE_PROFILING_DEVICE(dev)                                                              \
    auto dev = MakeHeadlessDevice();                                                                   \
    if (!dev)                                                                                          \
        GTEST_SKIP() << "no headless device available";                                                \
    if (!dev->GetQueryPool() || !dev->GetQueryPool()->IsValid() ||                                     \
        dev->GetQueryPool()->GetTimestampPeriod() <= 0.0)                                              \
        GTEST_SKIP() << "no timestamp support on this device";                                         \
    dev->GetQueryPool()->BeginFrame(dev->GetFrameIndex())

TEST(RGProfiling, DisabledByDefaultProducesNothing)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

    RunFrame(dev.get(), frame, 0, "P0", "P1");
    RunFrame(dev.get(), frame, 1, "P0", "P1");

    EXPECT_TRUE(frame.LastFrameProfiling().Passes.empty());
    EXPECT_EQ(frame.LastResolveStats().ResolvedPasses, 0u);
}

TEST(RGProfiling, ResolvesExactlyThePreviousFramesTimings)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);

    // Per-frame UNIQUE names: a copy-at-resolve regression (reading the reused
    // arena) or a slot-keying bug would surface the WRONG frame's names here.
    for (uint64_t n = 0; n < 3; ++n)
    {
        char a[32], b[32];
        std::snprintf(a, sizeof(a), "Depth.f%u", static_cast<uint32_t>(n));
        std::snprintf(b, sizeof(b), "World.f%u", static_cast<uint32_t>(n));
        RunFrame(dev.get(), frame, n, a, b);
        if (n == 0)
            continue;
        const RGFrame::RGProfilingSnapshot profiling = frame.LastFrameProfiling();
        EXPECT_EQ(profiling.ResolveStats.Frame, n - 1) << "the snapshot names the frame that recorded it";
        const auto& timings = profiling.Passes;
        ASSERT_EQ(timings.size(), 2u) << "one timing per live pass";
        char ea[32], eb[32];
        std::snprintf(ea, sizeof(ea), "Depth.f%u", static_cast<uint32_t>(n - 1));
        std::snprintf(eb, sizeof(eb), "World.f%u", static_cast<uint32_t>(n - 1));
        EXPECT_STREQ(timings[0].Name, ea) << "snapshot must be exactly the previous frame's";
        EXPECT_STREQ(timings[1].Name, eb);
    }

    const auto timings = frame.LastFrameProfiling().Passes;
    const auto stats = frame.LastResolveStats();
    EXPECT_EQ(stats.ResolvedPasses, 2u);
    EXPECT_EQ(stats.ReadFailures, 0u) << "slot was collected before resolve";
    EXPECT_EQ(stats.InvalidQueryIndices, 0u);
    for (const auto& t : timings)
    {
        EXPECT_GE(t.GpuSpanMs, 0.0); // a trivial clear can legally measure 0 ticks
        EXPECT_GT(t.CpuMs, 0.0);
        EXPECT_EQ(t.Queue, RGQueue::Graphics);
    }
    // Entries are in scheduled submission order; PassId joins same-frame data.
    EXPECT_EQ(timings[0].PassId, 0u);
    EXPECT_EQ(timings[1].PassId, 1u);
}

namespace
{
const RGFrame::RGPassTiming* FindPass(const RGFrame::RGProfilingSnapshot& profiling, const char* name)
{
    for (const RGFrame::RGPassTiming& pass : profiling.Passes)
        if (std::strcmp(pass.Name, name) == 0)
            return &pass;
    return nullptr;
}

// The pass that RunDrawThenCullFrames adds to Draw and Cull.
enum class ExtraPass : uint8_t
{
    None,
    GraphicsBeside, // a graphics pass "Beside" that Cull does not feed: it gives Cull work to overlap
    ComputeFirst    // a compute pass "Seed" with no inputs, declared before Draw: it opens the frame
};

// Three profiled frames of a graphics pass "Draw" and a compute pass "Cull" that reads Draw's target.
// Returns the rows of the second frame, which the third frame resolves.
RGFrame::RGProfilingSnapshot RunDrawThenCullFrames(IDevice* dev, RGFrame& frame, ExtraPass extra)
{
    BufferDesc bd;
    bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    for (uint64_t n = 0; n < 3; ++n)
    {
        frame.BeginFrame(n);
        if (extra == ExtraPass::ComputeFirst)
        {
            RGBuffer seed = frame.CreateBuffer("Seed", bd);
            frame.AddComputePass("Seed", 0, [&](RGPassBuilder& p) { p.Write(seed); }, [](RGContext&) {});
            frame.MarkOutput(seed);
        }
        RGTexture t = frame.CreateTexture("T", ColorDesc());
        RGBuffer out = frame.CreateBuffer("Out", bd);
        frame.AddPass("Draw", 0, [&](RGPassBuilder& p) { p.AttachColor(0, t, {.Load = RGLoadOp::Clear}); },
                      [](RGContext&) {});
        frame.AddComputePass("Cull", 0,
                             [&](RGPassBuilder& p)
                             {
                                 p.RequestAsyncCompute();
                                 p.Read(t);
                                 p.Write(out);
                             },
                             [](RGContext&) {});
        if (extra == ExtraPass::GraphicsBeside)
        {
            RGTexture beside = frame.CreateTexture("Beside", ColorDesc());
            frame.AddPass("Beside", 0,
                          [&](RGPassBuilder& p) { p.AttachColor(0, beside, {.Load = RGLoadOp::Clear}); },
                          [](RGContext&) {});
            frame.MarkOutput(beside);
        }
        frame.MarkOutput(out);
        frame.Execute();
        dev->WaitForIdle();
        dev->GetQueryPool()->BeginFrame(dev->GetFrameIndex());
    }
    return frame.LastFrameProfiling();
}

std::ptrdiff_t ComputeSubmissionCount(const RGFrame& frame)
{
    const auto& submissions = frame.Graph().Submissions();
    return std::count_if(submissions.begin(), submissions.end(), [](const RGSubmission& s)
                         { return s.PhysicalQueue == static_cast<uint8_t>(RGQueue::Compute); });
}
} // namespace

// A row's queue is the queue that ran the pass, not the queue the pass declared.
// A new RGFrame maps every queue onto graphics, as a device without a separate compute family does.
TEST(RGProfiling, ComputePassOnTheSingleQueueMapReportsTheGraphicsQueue)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);

    const RGFrame::RGProfilingSnapshot profiling = RunDrawThenCullFrames(dev.get(), frame, ExtraPass::None);
    ASSERT_EQ(ComputeSubmissionCount(frame), 0) << "every pass records on the graphics queue";
    const RGFrame::RGPassTiming* draw = FindPass(profiling, "Draw");
    const RGFrame::RGPassTiming* cull = FindPass(profiling, "Cull");
    ASSERT_NE(draw, nullptr);
    ASSERT_NE(cull, nullptr);
    EXPECT_EQ(draw->Queue, RGQueue::Graphics);
    EXPECT_EQ(cull->Queue, RGQueue::Graphics) << "Cull is declared for compute and runs on graphics";
    EXPECT_GE(cull->GpuSpanMs, 0.0);
}

// A submission's label is the queue of its first pass. When a compute pass opens the frame on the single-queue
// map, the only submission has the label Compute, and every pass still records on the graphics queue.
TEST(RGProfiling, ComputePassThatOpensTheSingleQueueSubmissionReportsTheGraphicsQueue)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);

    const RGFrame::RGProfilingSnapshot profiling = RunDrawThenCullFrames(dev.get(), frame, ExtraPass::ComputeFirst);
    const auto& submissions = frame.Graph().Submissions();
    ASSERT_EQ(submissions.size(), 1u);
    ASSERT_EQ(submissions[0].Queue, RGQueue::Compute) << "Seed opens the submission, so the label is Compute";
    ASSERT_EQ(submissions[0].PhysicalQueue, static_cast<uint8_t>(RGQueue::Graphics));
    ASSERT_EQ(profiling.Passes.size(), 3u);
    for (const RGFrame::RGPassTiming& pass : profiling.Passes)
        EXPECT_EQ(pass.Queue, RGQueue::Graphics) << pass.Name << " records on the graphics queue";
}

// With a separate compute queue, PlaceQueues moves a compute pass that no graphics work can overlap
// into the graphics submission.
TEST(RGProfiling, ComputePassThatPlaceQueuesMovesReportsTheGraphicsQueue)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    if (dev->GetComputeQueueFamilyIndex() == dev->GetGraphicsQueueFamilyIndex())
        GTEST_SKIP() << "no separate compute queue family";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);
    frame.SetProfilingEnabled(true);

    const RGFrame::RGProfilingSnapshot profiling = RunDrawThenCullFrames(dev.get(), frame, ExtraPass::None);
    ASSERT_EQ(ComputeSubmissionCount(frame), 0) << "nothing runs beside Cull, so Cull moves to graphics";
    const RGFrame::RGPassTiming* cull = FindPass(profiling, "Cull");
    ASSERT_NE(cull, nullptr);
    EXPECT_EQ(cull->Queue, RGQueue::Graphics);
}

TEST(RGProfiling, ComputePassBesideGraphicsWorkReportsTheComputeQueue)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    if (dev->GetComputeQueueFamilyIndex() == dev->GetGraphicsQueueFamilyIndex())
        GTEST_SKIP() << "no separate compute queue family";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);
    frame.SetProfilingEnabled(true);

    const RGFrame::RGProfilingSnapshot profiling = RunDrawThenCullFrames(dev.get(), frame, ExtraPass::GraphicsBeside);
    ASSERT_EQ(ComputeSubmissionCount(frame), 1) << "Beside gives Cull work to overlap, so Cull keeps its queue";
    const RGFrame::RGPassTiming* cull = FindPass(profiling, "Cull");
    const RGFrame::RGPassTiming* beside = FindPass(profiling, "Beside");
    ASSERT_NE(cull, nullptr);
    ASSERT_NE(beside, nullptr);
    EXPECT_EQ(cull->Queue, RGQueue::Compute);
    EXPECT_EQ(beside->Queue, RGQueue::Graphics);
}

// A missed slot collection (the caller-order contract violated) must surface
// as ReadFailures — visible in stats, never a stall or garbage values.
TEST(RGProfiling, MissedCollectionSurfacesAsReadFailures)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);

    RunFrame(dev.get(), frame, 0, "P0", "P1"); // ends with the slot collected + cached
    IQueryPool* qp = dev->GetQueryPool();
    const uint32_t slot = dev->GetFrameIndex();
    // Sabotage: drop the cached results, then reset the slice again — the next
    // resolve's fallback reads hit reset (unavailable) queries.
    qp->InvalidateCachedTimestampResults(slot);
    qp->BeginFrame(slot);
    qp->InvalidateCachedTimestampResults(slot);

    RunFrame(dev.get(), frame, 1, "P0", "P1"); // BeginFrame resolves frame 0's pending

    const auto stats = frame.LastResolveStats();
    if (stats.ResolvedPasses == 2 && stats.ReadFailures == 0)
        GTEST_SKIP() << "device served results despite the reset (no hostQueryReset)";
    EXPECT_EQ(stats.ReadFailures, 2u);
    EXPECT_EQ(stats.ResolvedPasses, 0u);
    for (const auto& t : frame.LastFrameProfiling().Passes)
        EXPECT_EQ(t.GpuSpanMs, 0.0) << "failed reads must publish zeros, not garbage";
}

// A timestamp whose command list is never submitted never becomes available. The slot
// collection must return without it, and the read of that query must fail.
// A stall of the suite in this test is its red state: the collection waits for that query.
TEST(RGProfiling, TimestampThatNeverExecutesDoesNotBlockCollection)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    IQueryPool* qp = dev->GetQueryPool();
    const uint32_t slot = dev->GetFrameIndex();
    qp->BeginFrame(slot);

    const uint32_t query = RecordTimestampThatNeverExecutes(dev.get(), qp);
    ASSERT_NE(query, UINT32_MAX);

    qp->BeginFrame(slot);

    QueryResult result;
    if (qp->GetTimestampResult(query, result))
        GTEST_SKIP() << "the query was never reset, so its availability is undefined (no hostQueryReset)";
    EXPECT_FALSE(result.Available);
}

// A collection that meets a query that never executed logs one warning that names the cause. A
// second such collection of the same pool logs none, so a lost list does not log every frame.
TEST(RGProfiling, TimestampThatNeverExecutesWarnsOnce)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    GameEngine::TestLog::ScopedUninitializedLoggerRestore loggerRestore;
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    Logger::Log::Warning("RGProfiling capture probe");

    IQueryPool* qp = dev->GetQueryPool();
    const uint32_t slot = dev->GetFrameIndex();
    qp->BeginFrame(slot);
    const uint32_t firstQuery = RecordTimestampThatNeverExecutes(dev.get(), qp);
    ASSERT_NE(firstQuery, UINT32_MAX);
    qp->BeginFrame(slot);

    QueryResult result;
    if (qp->GetTimestampResult(firstQuery, result))
        GTEST_SKIP() << "the query was never reset, so its availability is undefined (no hostQueryReset)";

    const uint32_t secondQuery = RecordTimestampThatNeverExecutes(dev.get(), qp);
    ASSERT_NE(secondQuery, UINT32_MAX);
    qp->BeginFrame(slot);

    Logger::Log::Flush();
    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "RGProfiling capture probe"), 1u)
        << "the capture is not live, so a count of zero below would prove nothing";
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "never executed"), 1u)
        << "one warning for the first collection, none for the second";
}

// 512 timestamps per device frame slot ⇒ 256 fully-bracketed passes; everything
// past the cap degrades to UINT32_MAX indices counted as InvalidQueryIndices.
TEST(RGProfiling, OverCapPassesDegradeToInvalidIndicesNotCorruption)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);

    constexpr uint32_t kPassCount = 280; // 560 wanted timestamps > 512 cap
    auto bigFrame = [&](uint64_t n)
    {
        frame.BeginFrame(n);
        char name[32];
        for (uint32_t i = 0; i < kPassCount; ++i)
        {
            std::snprintf(name, sizeof(name), "P%03u", i);
            RGTexture t = frame.CreateTexture(name, ColorDesc());
            frame.AddPass(name, 0,
                          [&](RGPassBuilder& p) { p.AttachColor(0, t, {.Load = RGLoadOp::Clear}); },
                          [](RGContext&) {});
            frame.MarkOutput(t);
        }
        frame.Execute();
        dev->WaitForIdle();
        dev->GetQueryPool()->BeginFrame(dev->GetFrameIndex());
    };
    bigFrame(0);
    bigFrame(1);

    const auto stats = frame.LastResolveStats();
    const auto timings = frame.LastFrameProfiling().Passes;
    ASSERT_EQ(timings.size(), kPassCount) << "every pass keeps its entry, capped or not";
    EXPECT_EQ(stats.ResolvedPasses + stats.InvalidQueryIndices + stats.ReadFailures, kPassCount);
    EXPECT_EQ(stats.InvalidQueryIndices, kPassCount - 256u);
    EXPECT_STREQ(timings[kPassCount - 1].Name, "P279") << "over-cap entries keep their names";
    EXPECT_EQ(timings[kPassCount - 1].GpuSpanMs, 0.0);
}

// Pass names are ARENA memory reset every frame, while results resolve a full
// latency window later — entries must carry their own copies. This pins
// pointer-retention of caller storage; copy-at-RESOLVE regressions are pinned
// by ResolvesExactlyThePreviousFramesTimings' per-frame-unique names.
TEST(RGProfiling, NamesSurviveArenaResetAcrossLatencyWindow)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);

    {
        std::string alpha = "Alpha";
        std::string beta = "Beta";
        RunFrame(dev.get(), frame, 0, alpha.c_str(), beta.c_str());
    } // caller name storage gone too

    // Next frame declares DIFFERENT names into the recycled arena, then
    // resolves frame 0's timings.
    RunFrame(dev.get(), frame, 1, "GammaGammaGamma", "DeltaDeltaDelta");

    const auto timings = frame.LastFrameProfiling().Passes;
    ASSERT_EQ(timings.size(), 2u);
    EXPECT_STREQ(timings[0].Name, "Alpha") << "dangling arena name (copy-at-write missed)";
    EXPECT_STREQ(timings[1].Name, "Beta");
}

TEST(RGProfiling, CulledPassNeverAppearsInTimings)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);

    for (uint64_t n = 0; n < 3; ++n)
        RunFrame(dev.get(), frame, n, "Live0", "Live1", /*declareCulledOrphan=*/true);

    const auto timings = frame.LastFrameProfiling().Passes;
    ASSERT_EQ(timings.size(), 2u);
    for (const auto& t : timings)
        EXPECT_STRNE(t.Name, "CulledOrphan");
}

TEST(RGProfiling, DisableClearsPublishedState)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);

    for (uint64_t n = 0; n < 3; ++n)
        RunFrame(dev.get(), frame, n, "P0", "P1");
    ASSERT_FALSE(frame.LastFrameProfiling().Passes.empty());

    frame.SetProfilingEnabled(false);
    EXPECT_TRUE(frame.LastFrameProfiling().Passes.empty());
    EXPECT_EQ(frame.LastFrameProfiling().ResolveStats.Frame, 0u);
    EXPECT_EQ(frame.LastResolveStats().ResolvedPasses, 0u);

    RunFrame(dev.get(), frame, 3, "P0", "P1"); // stays inert while disabled
    EXPECT_TRUE(frame.LastFrameProfiling().Passes.empty());
}

namespace
{
// A pc_compute dispatch of 8 x 4 x 2 one-invocation groups: 64 compute shader invocations.
constexpr uint64_t kDispatchInvocations = 64;

// pc_compute's push-constant block.
struct DispatchConstants
{
    int32_t A = 7;
    float B = 3.0f;
};

// A cleared colour target, then a compute pass that dispatches, both on the graphics queue.
// collectSlot false leaves out the pool's BeginFrame, so the slot is not read back.
void RunDispatchFrame(IDevice* dev, RGFrame& frame, uint64_t n, PipelineHandle compute, bool collectSlot = true)
{
    BufferDesc bd;
    bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    frame.BeginFrame(n);
    RGTexture t = frame.CreateTexture("T", ColorDesc());
    RGBuffer out = frame.CreateBuffer("Out", bd);
    frame.AddPass("Clear", 0, [&](RGPassBuilder& p) { p.AttachColor(0, t, {.Load = RGLoadOp::Clear}); },
                  [](RGContext&) {});
    frame.AddComputePass("Dispatch", 0,
                         [&](RGPassBuilder& p)
                         {
                             p.Read(t);
                             p.Write(out);
                         },
                         [compute](RGContext& ctx)
                         {
                             ctx.Cmd->SetPipeline(compute);
                             ctx.Cmd->SetPushConstants(DispatchConstants{});
                             ctx.Cmd->Dispatch(8, 4, 2);
                         });
    frame.MarkOutput(out);
    frame.Execute();
    dev->WaitForIdle();
    if (collectSlot)
        dev->GetQueryPool()->BeginFrame(dev->GetFrameIndex());
}

PipelineHandle CreateDispatchPipeline(IDevice* dev)
{
    PipelineDesc desc{};
    desc.type = PipelineType::Compute;
    desc.debugName = "RGProfilingDispatch";
    if (!Tests::ReadSpirvBytes("pc_compute.comp.spv", desc.computeShader))
        return {};
    return dev->CreatePipeline(desc);
}
} // namespace

// Off by default: profiled rows carry no query and no counters.
TEST(RGProfiling, PipelineStatisticsOffLeavesRowsWithoutCounters)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);
    const PipelineHandle compute = CreateDispatchPipeline(dev.get());
    ASSERT_TRUE(compute.IsValid()) << "pc_compute.comp.spv not found in CompileShaders output";

    for (uint64_t n = 0; n < 3; ++n)
        RunDispatchFrame(dev.get(), frame, n, compute);

    EXPECT_FALSE(frame.PipelineStatisticsEnabled());
    const auto timings = frame.LastFrameProfiling().Passes;
    ASSERT_EQ(timings.size(), 2u);
    for (const auto& t : timings)
    {
        EXPECT_EQ(t.StatisticsQuery, ~0u) << t.Name;
        EXPECT_EQ(t.StatisticsState, RGFrame::RGPassStatisticsState::Off) << t.Name;
    }
}

// On: each pass's counters are its own work, read with the timings a frame slot later.
// A device without the feature reports every row as unsupported instead.
TEST(RGProfiling, PipelineStatisticsCountEachPassOwnWork)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);
    frame.SetPipelineStatisticsEnabled(true);
    const PipelineHandle compute = CreateDispatchPipeline(dev.get());
    ASSERT_TRUE(compute.IsValid()) << "pc_compute.comp.spv not found in CompileShaders output";

    for (uint64_t n = 0; n < 3; ++n)
        RunDispatchFrame(dev.get(), frame, n, compute);

    const auto timings = frame.LastFrameProfiling().Passes;
    ASSERT_EQ(timings.size(), 2u);
    if (!frame.PipelineStatisticsSupported())
    {
        for (const auto& t : timings)
            EXPECT_EQ(t.StatisticsState, RGFrame::RGPassStatisticsState::Unsupported) << t.Name;
        return;
    }
    ASSERT_STREQ(timings[0].Name, "Clear");
    ASSERT_STREQ(timings[1].Name, "Dispatch");
    for (const auto& t : timings)
        ASSERT_EQ(t.StatisticsState, RGFrame::RGPassStatisticsState::Measured) << t.Name;
    EXPECT_EQ(timings[0].Statistics.ComputeShaderInvocations, 0u) << "a clear runs no shader";
    EXPECT_EQ(timings[0].Statistics.FragmentShaderInvocations, 0u);
    EXPECT_EQ(timings[1].Statistics.ComputeShaderInvocations, kDispatchInvocations);
    EXPECT_EQ(timings[1].Statistics.VertexShaderInvocations, 0u);

    // Off again: the next resolved rows carry no counters.
    frame.SetPipelineStatisticsEnabled(false);
    for (uint64_t n = 3; n < 5; ++n)
        RunDispatchFrame(dev.get(), frame, n, compute);
    for (const auto& t : frame.LastFrameProfiling().Passes)
        EXPECT_EQ(t.StatisticsState, RGFrame::RGPassStatisticsState::Off) << t.Name;
}

// A frame whose slot is not read back resolves as NotReady, not as an older frame's counters.
TEST(RGProfiling, PipelineStatisticsWithoutReadbackAreNotReady)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);
    frame.SetPipelineStatisticsEnabled(true);
    if (!frame.PipelineStatisticsSupported())
        GTEST_SKIP() << "no pipeline-statistics queries on this device";
    const PipelineHandle compute = CreateDispatchPipeline(dev.get());
    ASSERT_TRUE(compute.IsValid()) << "pc_compute.comp.spv not found in CompileShaders output";

    RunDispatchFrame(dev.get(), frame, 0, compute);
    RunDispatchFrame(dev.get(), frame, 1, compute, false);
    RunDispatchFrame(dev.get(), frame, 2, compute); // resolves frame 1's rows

    const auto timings = frame.LastFrameProfiling().Passes;
    ASSERT_EQ(timings.size(), 2u);
    for (const auto& t : timings)
        EXPECT_EQ(t.StatisticsState, RGFrame::RGPassStatisticsState::NotReady) << t.Name;
}

// Whatever the backend's timing granularity, the frame's distinct-span total is
// the sum over MEASUREMENTS, never over passes: a backend that hands several
// passes one encoder span must fold them, and one that times each pass on its
// own must fold nothing.
TEST(RGProfiling, DistinctSpanTotalCountsEachMeasurementOnce)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);

    RunFrame(dev.get(), frame, 0, "A", "B");
    RunFrame(dev.get(), frame, 1, "A", "B");

    const auto timings = frame.LastFrameProfiling().Passes;
    const auto stats = frame.LastResolveStats();
    ASSERT_EQ(timings.size(), 2u);
    const bool pipelinePoint = frame.TimingSemantics() == TimestampSemantics::PipelinePoint;

    double perPassSum = 0.0;
    uint32_t sharedFlagged = 0;
    for (const auto& t : timings)
    {
        perPassSum += t.GpuSpanMs;
        if (t.SpanShared)
        {
            ++sharedFlagged;
            // A shared span is shared WITH someone: another pass must report
            // the same work-unit pair.
            bool foundPartner = false;
            for (const auto& other : timings)
            {
                if (&other != &t && other.BeginUnit == t.BeginUnit && other.EndUnit == t.EndUnit)
                    foundPartner = true;
            }
            EXPECT_TRUE(foundPartner) << "SpanShared without a partner: " << t.Name;
        }
        if (pipelinePoint)
        {
            EXPECT_EQ(t.BeginUnit, IQueryPool::kInvalidTimestampUnit)
                << "per-command timestamps have no coarser work unit";
            EXPECT_FALSE(t.SpanShared);
        }
    }
    EXPECT_LE(stats.DistinctSpanGpuMs, perPassSum + 1e-9)
        << "folding duplicates can only shrink the total";
    EXPECT_LE(stats.SharedSpanPasses, sharedFlagged);
    if (pipelinePoint)
    {
        EXPECT_EQ(stats.SharedSpanPasses, 0u);
        EXPECT_NEAR(stats.DistinctSpanGpuMs, perPassSum, 1e-9);
    }
}

namespace
{
// A cleared colour target whose pass opens a scope with no draw, then a compute pass that
// dispatches under the scopes A, B, none and A again. Each dispatch is kDispatchInvocations.
void RunScopedDispatchFrame(IDevice* dev, RGFrame& frame, uint64_t n, PipelineHandle compute,
                            const char* skippedPass = nullptr)
{
    BufferDesc bd;
    bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    frame.BeginFrame(n);
    if (skippedPass)
        frame.NoteSkippedPass(skippedPass, RGFrame::RGSkippedPassState::Deferred);
    RGTexture t = frame.CreateTexture("T", ColorDesc());
    RGBuffer out = frame.CreateBuffer("Out", bd);
    frame.AddPass("Clear", 0, [&](RGPassBuilder& p) { p.AttachColor(0, t, {.Load = RGLoadOp::Clear}); },
                  [](RGContext& ctx) { ctx.SetProfilerScope("Empty"); });
    frame.AddComputePass("Dispatch", 0,
                         [&](RGPassBuilder& p)
                         {
                             p.Read(t);
                             p.Write(out);
                         },
                         [compute](RGContext& ctx)
                         {
                             ctx.Cmd->SetPipeline(compute);
                             for (const char* scope : {"A", "B", static_cast<const char*>(nullptr), "A"})
                             {
                                 ctx.SetProfilerScope(scope);
                                 ctx.Cmd->SetPushConstants(DispatchConstants{});
                                 ctx.Cmd->Dispatch(8, 4, 2);
                             }
                         });
    frame.MarkOutput(out);
    frame.Execute();
    dev->WaitForIdle();
    dev->GetQueryPool()->BeginFrame(dev->GetFrameIndex());
}

const RGFrame::RGScopeTiming* FindScope(const RGFrame::RGProfilingSnapshot& profiling, const char* name)
{
    for (const RGFrame::RGScopeTiming& scope : profiling.Scopes)
        if (std::strcmp(scope.Name, name) == 0)
            return &scope;
    return nullptr;
}
} // namespace

// A scope row per (pass, scope name) under its pass row. The pass row's counters are the sum of
// its own queries and its scopes' queries, so they hold the whole pass.
TEST(RGProfiling, ScopeRowsSplitThePassCountersAndSumToThePassRow)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);
    frame.SetPipelineStatisticsEnabled(true);
    if (!frame.PipelineStatisticsSupported())
        GTEST_SKIP() << "no pipeline-statistics queries on this device";
    const PipelineHandle compute = CreateDispatchPipeline(dev.get());
    ASSERT_TRUE(compute.IsValid()) << "pc_compute.comp.spv not found in CompileShaders output";

    for (uint64_t n = 0; n < 3; ++n)
        RunScopedDispatchFrame(dev.get(), frame, n, compute);

    const RGFrame::RGProfilingSnapshot profiling = frame.LastFrameProfiling();
    ASSERT_EQ(profiling.Passes.size(), 2u);
    ASSERT_STREQ(profiling.Passes[1].Name, "Dispatch");
    ASSERT_EQ(profiling.Passes[1].StatisticsState, RGFrame::RGPassStatisticsState::Measured);
    EXPECT_EQ(profiling.Passes[1].Statistics.ComputeShaderInvocations, 4 * kDispatchInvocations);

    ASSERT_EQ(profiling.Scopes.size(), 4u) << "the two ranges of scope A fold into one row; the gap is .Other";
    const RGFrame::RGScopeTiming* empty = FindScope(profiling, "Clear.Empty");
    const RGFrame::RGScopeTiming* a = FindScope(profiling, "Dispatch.A");
    const RGFrame::RGScopeTiming* b = FindScope(profiling, "Dispatch.B");
    const RGFrame::RGScopeTiming* other = FindScope(profiling, "Dispatch.Other");
    ASSERT_NE(empty, nullptr);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(other, nullptr) << "the unscoped dispatch gets the remainder row";
    EXPECT_EQ(FindScope(profiling, "Clear.Other"), nullptr) << "a zero remainder gets no row";
    EXPECT_EQ(empty->PassRow, 0u);
    EXPECT_EQ(a->PassRow, 1u);
    EXPECT_EQ(b->PassRow, 1u);
    EXPECT_EQ(other->PassRow, 1u);
    for (const RGFrame::RGScopeTiming* scope : {empty, a, b, other})
        ASSERT_EQ(scope->StatisticsState, RGFrame::RGPassStatisticsState::Measured) << scope->Name;
    EXPECT_EQ(empty->Statistics.ComputeShaderInvocations, 0u);
    EXPECT_EQ(a->Statistics.ComputeShaderInvocations, 2 * kDispatchInvocations);
    EXPECT_EQ(b->Statistics.ComputeShaderInvocations, kDispatchInvocations);
    EXPECT_EQ(other->Statistics.ComputeShaderInvocations, kDispatchInvocations);
    EXPECT_GE(profiling.Passes[1].GpuSpanMs, a->GpuSpanMs);
}

// With statistics off a scope records no query: each pass keeps exactly its two timestamps,
// so the frame issues the same queries as a frame without scopes.
TEST(RGProfiling, ScopesRecordNothingWithStatisticsOff)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);
    const PipelineHandle compute = CreateDispatchPipeline(dev.get());
    ASSERT_TRUE(compute.IsValid()) << "pc_compute.comp.spv not found in CompileShaders output";

    for (uint64_t n = 0; n < 3; ++n)
        RunScopedDispatchFrame(dev.get(), frame, n, compute);

    const RGFrame::RGProfilingSnapshot profiling = frame.LastFrameProfiling();
    EXPECT_TRUE(profiling.Scopes.empty());
    ASSERT_EQ(profiling.Passes.size(), 2u);
    for (const RGFrame::RGPassTiming& pass : profiling.Passes)
    {
        EXPECT_EQ(pass.StatisticsQuery, ~0u) << pass.Name;
        ASSERT_NE(pass.BeginQuery, ~0u) << pass.Name;
        EXPECT_EQ(pass.EndQuery, pass.BeginQuery + 1) << pass.Name << ": a query between the pass timestamps";
    }
    EXPECT_EQ(profiling.Passes[1].BeginQuery, profiling.Passes[0].EndQuery + 1);
}

// A pass that its feature skipped is a row with its state in the frame it was skipped in,
// and nothing with profiling off.
TEST(RGProfiling, SkippedPassIsReportedWithItsState)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    const PipelineHandle compute = CreateDispatchPipeline(dev.get());
    ASSERT_TRUE(compute.IsValid()) << "pc_compute.comp.spv not found in CompileShaders output";

    RunScopedDispatchFrame(dev.get(), frame, 0, compute, "Cascade0");
    frame.SetProfilingEnabled(true);
    RunScopedDispatchFrame(dev.get(), frame, 1, compute, "Cascade1");
    RunScopedDispatchFrame(dev.get(), frame, 2, compute);

    const RGFrame::RGProfilingSnapshot profiling = frame.LastFrameProfiling();
    ASSERT_EQ(profiling.Skipped.size(), 1u);
    EXPECT_STREQ(profiling.Skipped[0].Name, "Cascade1");
    EXPECT_EQ(profiling.Skipped[0].State, RGFrame::RGSkippedPassState::Deferred);

    RunScopedDispatchFrame(dev.get(), frame, 3, compute);
    EXPECT_TRUE(frame.LastFrameProfiling().Skipped.empty()) << "frame 2 skipped nothing";
}

// The statistics pool runs out inside a scoped pass. The pass row then holds only part of its
// counters, so it gets no .Other row, and the scope rows that were measured stay.
TEST(RGProfiling, PoolThatRunsOutInsideAScopedPassLeavesNoRemainderRow)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);
    frame.SetPipelineStatisticsEnabled(true);
    if (!frame.PipelineStatisticsSupported())
        GTEST_SKIP() << "no pipeline-statistics queries on this device";
    const PipelineHandle compute = CreateDispatchPipeline(dev.get());
    ASSERT_TRUE(compute.IsValid()) << "pc_compute.comp.spv not found in CompileShaders output";

    constexpr int kScopeRanges = 300;
    BufferDesc bd;
    bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    for (uint64_t n = 0; n < 3; ++n)
    {
        frame.BeginFrame(n);
        RGBuffer out = frame.CreateBuffer("Out", bd);
        frame.AddComputePass("Dispatch", 0, [&](RGPassBuilder& p) { p.Write(out); },
                             [compute](RGContext& ctx)
                             {
                                 ctx.Cmd->SetPipeline(compute);
                                 for (int i = 0; i < kScopeRanges; ++i)
                                 {
                                     ctx.SetProfilerScope("A");
                                     ctx.Cmd->SetPushConstants(DispatchConstants{});
                                     ctx.Cmd->Dispatch(8, 4, 2);
                                     ctx.SetProfilerScope(nullptr);
                                 }
                             });
        frame.MarkOutput(out);
        frame.Execute();
        dev->WaitForIdle();
        dev->GetQueryPool()->BeginFrame(dev->GetFrameIndex());
    }

    const RGFrame::RGProfilingSnapshot profiling = frame.LastFrameProfiling();
    ASSERT_EQ(profiling.Passes.size(), 1u);
    EXPECT_NE(profiling.Passes[0].StatisticsState, RGFrame::RGPassStatisticsState::Measured);
    const RGFrame::RGScopeTiming* a = FindScope(profiling, "Dispatch.A");
    ASSERT_NE(a, nullptr);
    EXPECT_GT(a->Statistics.ComputeShaderInvocations, profiling.Passes[0].Statistics.ComputeShaderInvocations)
        << "the measured ranges of A hold more than the partial pass row";
    EXPECT_EQ(FindScope(profiling, "Dispatch.Other"), nullptr) << "a partial pass row gets no remainder row";
}

TEST(RGProfiling, VulkanQueryPoolReportsSpanTicksForCompletedTimestampPair)
{
    RG_REQUIRE_PROFILING_DEVICE(dev);
    IQueryPool* qp = dev->GetQueryPool();
    ASSERT_EQ(qp->GetTimestampSemantics(), TimestampSemantics::PipelinePoint);

    const uint32_t slot = dev->GetFrameIndex();
    qp->BeginFrame(slot);
    auto cl = dev->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_NE(cl, nullptr);
    cl->Begin();
    qp->ResetQueries(cl.get());
    const uint32_t beginQuery = qp->WriteTimestamp(cl.get(), TimestampPoint::SpanBegin, "SpanBegin");
    const uint32_t endQuery = qp->WriteTimestamp(cl.get(), TimestampPoint::SpanEnd, "SpanEnd");
    cl->End();
    ASSERT_NE(beginQuery, ~0u);
    ASSERT_NE(endQuery, ~0u);

    dev->ExecuteCommandLists({cl.get()});
    dev->WaitForIdle();
    qp->BeginFrame(slot);

    QueryResult begin{};
    QueryResult end{};
    ASSERT_TRUE(qp->GetTimestampResult(beginQuery, begin) && begin.Available);
    ASSERT_TRUE(qp->GetTimestampResult(endQuery, end) && end.Available);

    uint64_t spanTicks = 0;
    EXPECT_TRUE(qp->GetTimestampSpanTicks(beginQuery, endQuery, spanTicks))
        << "Vulkan query pool must compute wrap-safe span ticks for a same-family timestamp pair";
    qp->InvalidateCachedTimestampResults(slot);
}

#if defined(RENDERING_HAS_VULKAN)
namespace
{
class WrappingStubQueryPool final : public IQueryPool
{
  public:
    struct SpanPair
    {
        uint64_t BeginTick = 0;
        uint64_t EndTick = 0;
    };

    WrappingStubQueryPool(std::vector<SpanPair> pairs, uint32_t validBits)
        : m_Pairs(std::move(pairs)), m_ValidBits(validBits)
    {
    }

    bool Initialize() override { return true; }
    void Shutdown() override {}
    void BeginFrame(uint32_t) override {}
    void InvalidateCachedTimestampResults(uint32_t) override {}
    void EndFrame() override {}
    bool SupportsTimestamps(const CommandList*) const override { return m_ValidBits > 0; }
    uint32_t WriteTimestamp(CommandList*, TimestampPoint, const std::string& = "") override { return UINT32_MAX; }
    TimestampSemantics GetTimestampSemantics() const override { return TimestampSemantics::PipelinePoint; }
    bool GetTimestampSpanTicks(uint32_t beginQuery, uint32_t endQuery, uint64_t& outTicks) const override
    {
        if ((beginQuery & 1u) != 0u || endQuery != beginQuery + 1u || m_ValidBits == 0u)
            return false;
        const size_t pairIndex = beginQuery / 2u;
        if (pairIndex >= m_Pairs.size())
            return false;
        return VulkanQueryPool::TimestampSupport::TrySpanTicksForValidBits(
            m_Pairs[pairIndex].BeginTick, m_Pairs[pairIndex].EndTick, m_ValidBits, outTicks);
    }
    uint32_t GetTimestampUnitId(uint32_t) const override { return kInvalidTimestampUnit; }
    uint32_t BeginOcclusionQuery(CommandList*, const std::string& = "") override { return UINT32_MAX; }
    void EndOcclusionQuery(CommandList*, uint32_t) override {}
    bool SupportsPipelineStatistics() const override { return false; }
    uint32_t BeginPipelineStats(CommandList*, const std::string& = "") override { return UINT32_MAX; }
    void EndPipelineStats(CommandList*, uint32_t) override {}
    bool GetTimestampResult(uint32_t queryIndex, QueryResult& outResult) override
    {
        outResult = QueryResult{};
        outResult.Type = QueryType::Timestamp;
        const size_t pairIndex = queryIndex / 2u;
        if (pairIndex >= m_Pairs.size())
            return false;
        outResult.Value = (queryIndex & 1u) == 0u ? m_Pairs[pairIndex].BeginTick : m_Pairs[pairIndex].EndTick;
        outResult.Available = true;
        return true;
    }
    bool GetOcclusionResult(uint32_t, QueryResult&) override { return false; }
    bool GetPipelineStatsResult(uint32_t, PipelineStatistics&) const override { return false; }
    double GetTimestampPeriod() const override { return 1000.0; }
    double TimestampToMs(uint64_t timestamp) const override { return static_cast<double>(timestamp) * 1e-3; }
    std::vector<QueryResult> GetAllTimestampResults() const override { return {}; }
    void ResetQueries(CommandList*) override {}
    bool IsValid() const override { return true; }
    void DebugPrintResults() const override {}

  private:
    std::vector<SpanPair> m_Pairs;
    uint32_t m_ValidBits = 0;
};
} // namespace

TEST(RGProfiling, ResolvePassGpuTimestampsPreservesWrapped36BitSpanAndSkipsUnsupportedQueueOverflow)
{
    constexpr uint64_t k36BitLimit = uint64_t{1} << 36;
    WrappingStubQueryPool stubPool(
        {{k36BitLimit - 10, 20}, {200, 100}, {100, k36BitLimit - 100}}, 36);
    RGFrame frame(nullptr, nullptr, nullptr, nullptr);

    RGFrame::RGPassTiming wrappedPass;
    wrappedPass.BeginQuery = 0u;
    wrappedPass.EndQuery = 1u;
    wrappedPass.QueueSupportsTimestamps = true;

    RGFrame::RGPassTiming unsupportedQueuePass;
    unsupportedQueuePass.BeginQuery = ~0u;
    unsupportedQueuePass.EndQuery = ~0u;
    unsupportedQueuePass.QueueSupportsTimestamps = false;

    RGFrame::RGPassTiming poolCappedPass;
    poolCappedPass.BeginQuery = ~0u;
    poolCappedPass.EndQuery = ~0u;
    poolCappedPass.QueueSupportsTimestamps = true;

    // End precedes begin by 100 ticks: masked 36-bit delta is 2^36 - 100 > 2^35.
    RGFrame::RGPassTiming invertedPass;
    invertedPass.BeginQuery = 2u;
    invertedPass.EndQuery = 3u;
    invertedPass.QueueSupportsTimestamps = true;

    // Inverted pair across the 36-bit wrap: raw end > raw begin, masked delta is 2^36 - 200 > 2^35.
    RGFrame::RGPassTiming wrapInvertedPass;
    wrapInvertedPass.BeginQuery = 4u;
    wrapInvertedPass.EndQuery = 5u;
    wrapInvertedPass.QueueSupportsTimestamps = true;

    std::vector<RGFrame::RGPassTiming> pending = {
        wrappedPass, unsupportedQueuePass, poolCappedPass, invertedPass, wrapInvertedPass};
    const RGFrame::RGProfilingResolveStats stats = frame.ResolvePassGpuTimestamps(pending, &stubPool);

    EXPECT_EQ(stats.ResolvedPasses, 1u);
    EXPECT_EQ(stats.NonMonotonic, 2u);
    EXPECT_EQ(stats.InvalidQueryIndices, 1u);
    EXPECT_DOUBLE_EQ(pending[0].GpuSpanMs, stubPool.TimestampToMs(30u));
    EXPECT_DOUBLE_EQ(pending[1].GpuSpanMs, 0.0);
    EXPECT_DOUBLE_EQ(pending[2].GpuSpanMs, 0.0);
    EXPECT_DOUBLE_EQ(pending[3].GpuSpanMs, 0.0);
    EXPECT_DOUBLE_EQ(pending[4].GpuSpanMs, 0.0);
}
#endif
