// Stage 2b-3.2: command recording + submission over the REAL device. Execute()
// now records actual command buffers (barriers → render passes → pass lambdas)
// and submits them with timeline-semaphore sync. The debug-layer variant is the
// in-process arm of the VUID gate (the strict log assertion runs in the editor
// during Stage-3 validation).

#include "AllocationCountSkip.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "RGFrameTestAccess.h"
#include "RGRecordStubDevice.h"
#include "RecordingVulkanDevice.h"
#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/Pipeline/FramePipelineWork.h"
#include "Rendering/Core/QueryPool.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Source/Vulkan/VulkanCommandList.h"
#include "Tests/RenderGraph/RGTestDevice.h"
#include "Types/FunctionRef.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::RenderGraph;

namespace
{
// The gate tests below read the validation VERDICT from GetValidationStats and
// fail the gtest assertion with the per-VUID table on any error. The
// process-wide abort-on-error default (GE_VK_VALIDATION_ASSERT) would kill the
// run before that evidence is collected — disarm it before any device work
// (the enable caches on the first error, so set it process-wide).
void DisarmValidationAssert()
{
#if defined(_WIN32)
    _putenv_s("GE_VK_VALIDATION_ASSERT", "0");
#else
    setenv("GE_VK_VALIDATION_ASSERT", "0", 1);
#endif
}

// Failure-message dump: the per-VUID table with first-occurrence context.
std::string VuidSummary(const ValidationStats& stats)
{
    std::string s = "errors=" + std::to_string(stats.ErrorCount) +
                    " warnings=" + std::to_string(stats.WarningCount);
    for (const auto& v : stats.Vuids)
    {
        s += "\n  [" + std::string(v.IsError ? "ERROR" : "warn") + " x" +
             std::to_string(v.Count) + "] " + v.Vuid;
        if (!v.FirstObjects.empty())
            s += " objects: " + v.FirstObjects;
        if (!v.FirstLabels.empty())
            s += " labels: " + v.FirstLabels;
        if (!v.FirstMessage.empty())
            s += "\n    " + v.FirstMessage;
    }
    return s;
}

std::unique_ptr<IDevice> MakeDevice(bool debugLayer)
{
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.enableDynamicRendering = true;
    dd.enableSwapchain = false;
    dd.enableDebugLayer = debugLayer;
    auto dev = DeviceFactory::CreateDevice(dd);
    if (!dev || !dev->Initialize(dd))
        return nullptr;
    return dev;
}

TextureDesc ColorDesc(uint32_t w = 64, uint32_t h = 64)
{
    TextureDesc d;
    d.width = w;
    d.height = h;
    d.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    d.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget);
    return d;
}

TextureDesc DepthDesc(uint32_t w = 64, uint32_t h = 64)
{
    TextureDesc d;
    d.width = w;
    d.height = h;
    d.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    d.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
    return d;
}

struct FramePools
{
    RGResourcePool Persistent;
    RGTransientPool Transient;
    RGUploadRing Ring;
    explicit FramePools(IDevice* d) : Persistent(d), Transient(d), Ring(d, 2, 4096) {}
};

// A small editor-shaped frame: depth prepass -> compute cull beside a shadow pass ->
// world (color+depth attach, reads cull buffer) -> post (reads color and shadow). Returns
// the number of lambdas that observed a live command list.
uint32_t BuildAndExecuteFrame(RGFrame& frame, uint64_t frameIndex, int32_t depthPhase = 0)
{
    frame.BeginFrame(frameIndex);
    uint32_t sawCmd = 0;

    RGTexture depth = frame.CreateTexture("Depth", DepthDesc());
    RGTexture shadow = frame.CreateTexture("Shadow", DepthDesc());
    RGTexture color = frame.CreateTexture("Color", ColorDesc());
    RGTexture ldr = frame.CreateTexture("LDR", ColorDesc());
    BufferDesc cullDesc;
    cullDesc.size = 4096;
    cullDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    RGBuffer cull = frame.CreateBuffer("CullArgs", cullDesc);

    auto see = [&](RGContext& ctx)
    {
        if (ctx.Cmd != nullptr)
            ++sawCmd;
    };

    frame.AddPass("DepthPrepass", depthPhase,
                  [&](RGPassBuilder& p)
                  { p.AttachDepth(depth, {.Load = RGLoadOp::Clear, .Clear = {.Depth = 0.0f}}); },
                  [&see](RGContext& ctx) { see(ctx); });
    frame.AddComputePass("ClusterCull", 0,
                         [&](RGPassBuilder& p)
                         {
                             p.RequestAsyncCompute();
                             p.Read(depth); // sampled on the compute queue
                             p.Write(cull);
                         },
                         [&see](RGContext& ctx) { see(ctx); });
    frame.AddPass("Shadow", 0,
                  [&](RGPassBuilder& p)
                  { p.AttachDepth(shadow, {.Load = RGLoadOp::Clear, .Clear = {.Depth = 0.0f}}); },
                  [&see](RGContext& ctx) { see(ctx); });
    frame.AddPass("World", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.AttachColor(0, color, {.Load = RGLoadOp::Clear, .Clear = {.Color = {0, 0, 0, 1}}});
                      p.AttachDepth(depth, {.Load = RGLoadOp::Load}, RGDepthAccess::ReadOnly);
                      p.Read(cull);
                  },
                  [&see](RGContext& ctx) { see(ctx); });
    frame.AddPass("Post", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.Read(color);
                      p.Read(shadow);
                      p.AttachColor(0, ldr, {.Load = RGLoadOp::DontCare});
                  },
                  [&see](RGContext& ctx) { see(ctx); });
    frame.MarkOutput(ldr);
    frame.Execute();
    return sawCmd;
}

// The exposure history's shape: a compute pass rewrites a persistent buffer that a graphics pass of
// the same frame reads. The next frame's rewrite must be ordered after this frame's read.
void ExecuteHistoryFrame(RGFrame& frame, uint64_t frameIndex)
{
    frame.BeginFrame(frameIndex);
    BufferDesc historyDesc;
    historyDesc.size = 16;
    historyDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    RGBuffer history = frame.ImportPersistentBuffer("CrossFrame.History", historyDesc);
    RGTexture color = frame.CreateTexture("CrossFrame.Color", ColorDesc());
    RGTexture beside = frame.CreateTexture("CrossFrame.Beside", ColorDesc());
    // Graphics work beside the rewrite, so the rewrite keeps the compute queue.
    frame.AddPass(
        "CrossFrame.Beside", 0, [&](RGPassBuilder& p) { p.AttachColor(0, beside, {.Load = RGLoadOp::Clear}); },
        [](RGContext&) {});
    frame.AddComputePass(
        "CrossFrame.Write", 0, [&](RGPassBuilder& p) { p.RequestAsyncCompute(); p.Write(history); }, [](RGContext&) {});
    frame.AddPass(
        "CrossFrame.Read", 0,
        [&](RGPassBuilder& p)
        {
            p.Read(history);
            p.AttachColor(0, color, {.Load = RGLoadOp::Clear});
        },
        [](RGContext&) {});
    frame.MarkOutput(color);
    frame.MarkOutput(beside);
    frame.Execute();
}

uint64_t ComputeGraphicsWaitValue(const RGFrame& frame)
{
    for (const RGSubmission& s : frame.Graph().Submissions())
    {
        if (s.Queue != RGQueue::Compute)
            continue;
        for (uint32_t i = 0; i < s.WaitCount; ++i)
            if (s.Waits[i].Queue == static_cast<uint32_t>(RGQueue::Graphics))
                return s.Waits[i].Value;
    }
    return 0;
}
} // namespace

TEST(RGRecord, RecordsSubmitsAndSignalsAcrossQueues)
{
    auto dev = MakeDevice(/*debugLayer=*/false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    EXPECT_FALSE(frame.AsyncComputeEnabled());
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap); // true-async pin
    EXPECT_TRUE(frame.AsyncComputeEnabled());

    const uint32_t sawCmd = BuildAndExecuteFrame(frame, 0);
    dev->WaitForIdle();

    EXPECT_EQ(sawCmd, 5u) << "every pass lambda must receive a live CommandList";
    const auto& stats = frame.Stats();
    // Graphics{DepthPrepass} -> Compute{ClusterCull} beside Graphics{Shadow} -> Graphics{World, Post}.
    EXPECT_EQ(stats.SubmissionsMade, 4u);
    EXPECT_EQ(stats.RenderPassesBegun, 4u) << "four raster passes, compute has none";
    EXPECT_GT(stats.BarrierBatchesEmitted, 0u);

    // Hoist accounting: every BottomOfPipe-sourced IR barrier was hoisted, and
    // everything emitted is accounted for.
    uint32_t bottomSourced = 0;
    for (const RGBarrier& b : frame.Graph().Barriers())
        if (b.SrcStage & RGStage::BottomOfPipe)
            ++bottomSourced;
    EXPECT_EQ(stats.BarriersHoisted, bottomSourced);
    EXPECT_EQ(stats.BarriersEmitted, frame.Graph().BarrierCount());
    EXPECT_GT(stats.BarriersHoisted, 0u) << "first-use inits exist in this frame";

    // Cross-queue timeline sync was planned: compute waits on graphics, Shadow beside it waits on
    // nothing, World waits on compute.
    ASSERT_EQ(frame.Graph().Submissions().size(), 4u);
    EXPECT_GT(frame.Graph().Submissions()[1].WaitCount, 0u);
    EXPECT_EQ(frame.Graph().Submissions()[2].WaitCount, 0u);
    EXPECT_GT(frame.Graph().Submissions()[3].WaitCount, 0u);

    // Frame 2: persistent command lists + timelines reused; signal values advance.
    const uint32_t sawCmd2 = BuildAndExecuteFrame(frame, 1);
    dev->WaitForIdle();
    EXPECT_EQ(sawCmd2, 5u);
    EXPECT_GT(frame.Graph().Submissions()[0].SignalValue, 1u)
        << "timeline values persist across frames";
}

TEST(RGRecord, AliasedQueueMapCollapsesToSingleSubmission)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    // kSingleQueueMap is the DEFAULT — this pin runs it unmodified.

    BuildAndExecuteFrame(frame, 0);
    dev->WaitForIdle();

    EXPECT_EQ(frame.Stats().SubmissionsMade, 1u) << "aliased queues collapse the fork/join";
    ASSERT_EQ(frame.Graph().Submissions().size(), 1u);
    EXPECT_EQ(frame.Graph().Submissions()[0].WaitCount, 0u);
}

// A compute pass that reads the graphics pass before it and feeds the graphics pass after it
// has no graphics work to overlap: on separate queues it runs on the graphics queue, in one
// submission, and records device-clean.
TEST(RGRecord, ComputePassWithNoGraphicsBesideItRunsOnTheGraphicsQueue)
{
    DisarmValidationAssert();
    auto dev = MakeDevice(/*debugLayer=*/true);
    if (!dev)
        dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);
    frame.BeginFrame(0);

    RGTexture depth = frame.CreateTexture("Serial.Depth", DepthDesc());
    RGTexture color = frame.CreateTexture("Serial.Color", ColorDesc());
    BufferDesc resolvedDesc;
    resolvedDesc.size = 4096;
    resolvedDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    RGBuffer resolved = frame.CreateBuffer("Serial.Resolved", resolvedDesc);
    frame.AddPass("Serial.DepthPrepass", 0,
                  [&](RGPassBuilder& p)
                  { p.AttachDepth(depth, {.Load = RGLoadOp::Clear, .Clear = {.Depth = 0.0f}}); },
                  [](RGContext&) {});
    frame.AddComputePass("Serial.DepthResolve", 0,
                         [&](RGPassBuilder& p)
                         {
                             p.RequestAsyncCompute();
                             p.Read(depth);
                             p.Write(resolved);
                         },
                         [](RGContext&) {});
    frame.AddPass("Serial.World", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.Read(resolved);
                      p.AttachColor(0, color, {.Load = RGLoadOp::Clear});
                  },
                  [](RGContext&) {});
    frame.MarkOutput(color);
    dev->ResetValidationStats();
    frame.Execute();
    dev->WaitForIdle();

    EXPECT_EQ(frame.Stats().SubmissionsMade, 1u);
    ASSERT_EQ(frame.Graph().Submissions().size(), 1u);
    EXPECT_EQ(frame.Graph().Submissions()[0].Queue, RGQueue::Graphics);
    EXPECT_EQ(frame.Graph().Submissions()[0].WaitCount, 0u);
    const ValidationStats stats = dev->GetValidationStats();
    EXPECT_EQ(stats.ErrorCount, 0u) << VuidSummary(stats);
}

// Gate-1 fleet pin: a collapsed-map frame whose FIRST scheduled pass is
// COMPUTE. The submission takes its logical label from that first pass —
// before the physical-queue recording fix, the whole frame (render passes
// included) recorded into a compute-family command buffer and submitted on
// the compute queue. The pin: one submission, all render passes begun, and
// the recording is device-clean (validation layer when available).
TEST(RGRecord, ComputeFirstFrameUnderCollapsedMapRecordsOnGraphics)
{
    auto dev = MakeDevice(/*debugLayer=*/true);
    if (!dev)
        dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    RGTexture color = frame.CreateTexture("CF.Color", ColorDesc());
    BufferDesc bd{};
    bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    RGBuffer data = frame.CreateBuffer("CF.Data", bd);

    // Compute FIRST (no graphics pass precedes it in declaration or schedule).
    frame.AddComputePass("CF.Seed", -100,
                         [&](RGPassBuilder& p) { p.Write(data); },
                         [](RGContext&) {});
    frame.AddPass("CF.World", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.Read(data);
                      p.AttachColor(0, color, {.Load = RGLoadOp::Clear});
                  },
                  [](RGContext&) {});
    frame.MarkOutput(color);
    frame.Execute();
    dev->WaitForIdle();

    EXPECT_EQ(frame.Stats().SubmissionsMade, 1u) << "collapsed map: one submission";
    EXPECT_EQ(frame.Stats().RenderPassesBegun, 1u)
        << "the render pass must record (a compute-family command buffer would reject it)";
    ASSERT_EQ(frame.Graph().Submissions().size(), 1u);
    EXPECT_EQ(frame.Graph().Submissions()[0].Queue, RGQueue::Compute)
        << "the submission label IS compute-first — the recording must key on PhysicalQueue";
    EXPECT_EQ(frame.Graph().Submissions()[0].PhysicalQueue, 0u);
}

// The in-process arm of the VUID gate: the same frame recorded under the
// Vulkan validation layer, with the layer's verdict READ BACK — reset the
// stats, execute, assert zero errors (the per-VUID table prints on failure).
// Necessary, not sufficient: no VUID ties image layouts to queue capability,
// so a clean run proves the recorded stage masks are legal, not that
// transitions execute on the right queue — the structural RGSubmission/
// RGBarrier tests carry that half.
TEST(RGRecord, ValidationLayerFrameExecutesClean)
{
    DisarmValidationAssert();
    auto dev = MakeDevice(/*debugLayer=*/true);
    if (!dev)
        GTEST_SKIP() << "no validation-layer device available";
    if (!dev->GetValidationStats().Enabled)
        GTEST_SKIP() << "validation layer not present on this machine";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap); // true-async pin

    dev->ResetValidationStats(); // exclude device-creation noise from the window

    const uint32_t sawCmd = BuildAndExecuteFrame(frame, 0);
    dev->WaitForIdle();
    EXPECT_EQ(sawCmd, 5u);
    EXPECT_EQ(frame.Stats().SubmissionsMade, 4u);

    BuildAndExecuteFrame(frame, 1); // second frame exercises import/reuse paths
    dev->WaitForIdle();

    const ValidationStats stats = dev->GetValidationStats();
    EXPECT_EQ(stats.ErrorCount, 0u) << VuidSummary(stats);
}

// The cross-physical transition gate on a real device: graphics renders into a
// colour attachment, compute samples it (§1's IBL_EnvCapture crossing). The
// ColorAttachment->ShaderReadOnly transition must record at the GRAPHICS tail —
// the only queue where COLOR_ATTACHMENT_OUTPUT is a legal source stage — and
// the frame must still validate clean. Necessary, not sufficient: no VUID ties
// a layout to queue capability, so the placement half is asserted structurally
// and the layer only certifies the recorded masks.
TEST(RGRecord, CrossQueueLayoutTransitionRecordsAtTheProducerTailAndValidatesClean)
{
    DisarmValidationAssert();
    auto dev = MakeDevice(/*debugLayer=*/true);
    if (!dev)
        GTEST_SKIP() << "no validation-layer device available";
    const bool validationActive = dev->GetValidationStats().Enabled;
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap); // true-async pin

    dev->ResetValidationStats();

    frame.BeginFrame(0);
    RGTexture cap = frame.CreateTexture("Xq.Capture", ColorDesc());
    TextureDesc mipDesc = ColorDesc();
    mipDesc.usage =
        static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::UnorderedAccess);
    RGTexture mip = frame.CreateTexture("Xq.Mip", mipDesc);
    frame.AddPass("Xq.Capture", 0,
                  [&](RGPassBuilder& p) { p.AttachColor(0, cap, {.Load = RGLoadOp::Clear}); },
                  [](RGContext&) {});
    frame.AddComputePass("Xq.Downsample", 0,
                         [&](RGPassBuilder& p)
                         {
                             p.RequestAsyncCompute();
                             p.Read(cap, RGTextureRead::Sampled);
                             p.Write(mip, RGTextureWrite::Storage);
                         },
                         [](RGContext&) {});
    // Graphics work beside Downsample, so Downsample keeps the compute queue.
    RGTexture beside = frame.CreateTexture("Xq.Beside", ColorDesc());
    frame.AddPass("Xq.Beside", 0,
                  [&](RGPassBuilder& p) { p.AttachColor(0, beside, {.Load = RGLoadOp::Clear}); },
                  [](RGContext&) {});
    frame.MarkOutput(mip);
    frame.MarkOutput(beside);
    frame.Execute();
    dev->WaitForIdle();

    const auto& subs = frame.Graph().Submissions();
    ASSERT_EQ(subs.size(), 3u);
    EXPECT_EQ(subs[0].Queue, RGQueue::Graphics);
    EXPECT_EQ(std::count_if(subs.begin(), subs.end(), [](const RGSubmission& s) { return s.Queue == RGQueue::Compute; }),
              1);

    const auto& barriers = frame.Graph().Barriers();
    const auto& placement = frame.Graph().BarrierSubmissions();
    ASSERT_EQ(placement.size(), barriers.size());
    uint32_t crossings = 0;
    for (uint32_t i = 0; i < barriers.size(); ++i)
    {
        const RGBarrier& b = barriers[i];
        if (b.Resource != cap.Id || !b.IsTexture || b.OldLayout != RGImageLayout::ColorAttachment ||
            b.NewLayout != RGImageLayout::ShaderReadOnly)
            continue;
        ++crossings;
        EXPECT_EQ(b.SrcStage, RGStage::ColorAttachmentOutput);
        EXPECT_EQ(placement[i], 0u)
            << "the attachment->sampled transition must record on the graphics submission";
    }
    EXPECT_EQ(crossings, 1u) << "exactly ONE barrier per crossing";

    if (!validationActive)
        GTEST_SKIP() << "validation layer not present: placement asserted, verdict unavailable";
    const ValidationStats stats = dev->GetValidationStats();
    EXPECT_EQ(stats.ErrorCount, 0u) << VuidSummary(stats);
}

// A transition the plan places on another submission still leaves its layout on the
// consuming pass's list: compute clears a texture, graphics copies it to a buffer, and the
// CopyDst -> CopySrc transition records at the compute tail. The copy reads the layout from
// its own list's record, so it is not refused, the texels come back, and the frame validates.
TEST(RGRecord, CrossQueueTransitionLeavesItsLayoutOnTheConsumerList)
{
    DisarmValidationAssert();
    auto dev = MakeDevice(/*debugLayer=*/true);
    if (!dev)
        GTEST_SKIP() << "no validation-layer device available";
    if (dev->GetComputeQueueFamilyIndex() == dev->GetGraphicsQueueFamilyIndex())
        GTEST_SKIP() << "no separate compute queue family: every transition records on one list";
    const bool validationActive = dev->GetValidationStats().Enabled;
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);
    dev->ResetValidationStats();

    constexpr uint32_t kSize = 8;
    constexpr size_t kBytes = static_cast<size_t>(kSize) * kSize * 4;
    const BufferHandle readback = dev->CreateReadbackBuffer(kBytes, "Xq.CopyReadback");
    ASSERT_TRUE(readback.IsValid());

    frame.BeginFrame(0);
    TextureDesc desc = ColorDesc(kSize, kSize);
    desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferSrc |
                                       TextureUsage::TransferDst);
    RGTexture tex = frame.CreateTexture("Xq.Cleared", desc);
    frame.AddComputePass("Xq.Clear", 0,
                         [&](RGPassBuilder& p)
                         {
                             p.RequestAsyncCompute();
                             p.Write(tex, RGTextureWrite::CopyDst);
                         },
                         [tex](RGContext& ctx)
                         {
                             const GameEngine::ColorLinear white(1.0f, 1.0f, 1.0f, 1.0f);
                             ctx.Cmd->ClearColorImageSubresource(ctx.GetTexture(tex), 0, 0, white);
                         });
    // Graphics work beside Clear that Copy also reads, so it runs before Copy and Clear keeps the compute queue.
    RGTexture beside = frame.CreateTexture("Xq.Beside", ColorDesc(kSize, kSize));
    frame.AddPass("Xq.Beside", 0,
                  [&](RGPassBuilder& p) { p.AttachColor(0, beside, {.Load = RGLoadOp::Clear}); },
                  [](RGContext&) {});
    frame.AddPass("Xq.Copy", 1,
                  [&](RGPassBuilder& p)
                  {
                      p.Read(tex, RGTextureRead::CopySrc);
                      p.Read(beside, RGTextureRead::Sampled);
                      p.PreventCulling();
                  },
                  [tex, readback](RGContext& ctx)
                  {
                      ctx.Cmd->CopyTextureSubresourceToBuffer(ctx.GetTexture(tex), 0, 0, readback, kSize,
                                                              kSize);
                  });
    frame.Execute();
    dev->WaitForIdle();

    const auto& barriers = frame.Graph().Barriers();
    const auto& placement = frame.Graph().BarrierSubmissions();
    ASSERT_EQ(placement.size(), barriers.size());
    bool relocated = false;
    for (uint32_t i = 0; i < barriers.size(); ++i)
    {
        const RGBarrier& b = barriers[i];
        relocated |= b.Resource == tex.Id && b.NewLayout == RGImageLayout::TransferSrc && placement[i] != kInvalidId;
    }
    ASSERT_TRUE(relocated) << "the transition into the copy source must record on the compute tail; the check is void";

    const auto* bytes = static_cast<const uint8_t*>(dev->MapBuffer(readback));
    ASSERT_NE(bytes, nullptr);
    size_t whiteBytes = 0;
    for (size_t i = 0; i < kBytes; ++i)
        whiteBytes += bytes[i] == 255 ? 1u : 0u;
    dev->UnmapBuffer(readback);
    dev->DestroyBuffer(readback);
    EXPECT_EQ(whiteBytes, kBytes) << "the copy was refused or read a discarded image";

    if (!validationActive)
        GTEST_SKIP() << "validation layer not present: the texels are asserted, the layout verdict is unavailable";
    const ValidationStats stats = dev->GetValidationStats();
    EXPECT_EQ(stats.ErrorCount, 0u) << VuidSummary(stats);
}

// The export-hole gate: a compute pass writes a persistent texture whose
// export contract restores ShaderReadOnly, under the identity (true-async)
// map on a real device. The restore must record at the COMPUTE tail — the
// queue that owns the cells — not on the last graphics submission (the old
// placement raced the compute write in release and asserted in debug; the
// Settle workarounds existed to dodge exactly this shape). Frame 1 then
// samples the texture on graphics, proving the resting-state claim the
// export wrote back is TRUE on the device (a false claim is a layout
// mismatch the validation layer reports).
TEST(RGRecord, ComputeWrittenExportRecordsAtItsQueueTailAndValidatesClean)
{
    DisarmValidationAssert();
    auto dev = MakeDevice(/*debugLayer=*/true);
    if (!dev)
        GTEST_SKIP() << "no validation-layer device available";
    const bool validationActive = dev->GetValidationStats().Enabled;
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap); // true-async pin

    dev->ResetValidationStats();

    // Frame 0 — the bake shape: graphics work first, then the compute bake.
    frame.BeginFrame(0);
    TextureDesc bakeDesc = ColorDesc();
    bakeDesc.usage =
        static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::UnorderedAccess);
    RGTexture baked = frame.ImportPersistentTexture("Exp.Baked", bakeDesc);
    RGTexture color = frame.CreateTexture("Exp.Color", ColorDesc());
    frame.AddPass("Exp.World", 0,
                  [&](RGPassBuilder& p)
                  { p.AttachColor(0, color, {.Load = RGLoadOp::Clear}); },
                  [](RGContext&) {});
    frame.AddComputePass("Exp.Bake", 0,
                         [&](RGPassBuilder& p) { p.RequestAsyncCompute(); p.Write(baked, RGTextureWrite::Storage); },
                         [](RGContext&) {});
    frame.MarkOutput(color);
    frame.MarkOutput(baked, RGImageLayout::ShaderReadOnly);
    frame.Execute();
    dev->WaitForIdle();

    // Structure: [graphics, compute] submissions; ONE export barrier (the
    // restore), owned by the compute queue and placed at the compute tail.
    const auto& subs = frame.Graph().Submissions();
    ASSERT_EQ(subs.size(), 2u);
    EXPECT_EQ(subs[0].Queue, RGQueue::Graphics);
    EXPECT_EQ(subs[1].Queue, RGQueue::Compute);
    const RGBarrierBatch* exportBatch = nullptr;
    for (const RGBarrierBatch& bb : frame.Graph().BarrierBatches())
        if (bb.Pass == kInvalidId)
            exportBatch = &bb;
    ASSERT_NE(exportBatch, nullptr);
    ASSERT_EQ(exportBatch->Count, 1u) << "exactly the baked texture's restore";
    EXPECT_EQ(frame.Graph().BarrierSubmissions()[exportBatch->First], 1u)
        << "the restore must record on the compute submission that owns the cells";
    const RGBarrierBatch* sentinel = nullptr;
    for (const RGBarrierBatch& bb : frame.Graph().BarrierBatches())
        if (bb.Pass == kInvalidId)
            sentinel = &bb;
    ASSERT_NE(sentinel, nullptr);
    const RGBarrier& restore = frame.Graph().Barriers()[sentinel->First];
    EXPECT_EQ(restore.OldLayout, RGImageLayout::General);
    EXPECT_EQ(restore.NewLayout, RGImageLayout::ShaderReadOnly);
    EXPECT_EQ(restore.SrcQueue, static_cast<uint32_t>(RGQueue::Compute));
    EXPECT_EQ(frame.Graph().FinalLayout(baked.Id), RGImageLayout::ShaderReadOnly);
    EXPECT_EQ(pools.Persistent.GetState("Exp.Baked"), ResourceState::ShaderResource)
        << "the pool must carry the exported resting state into frame 1";

    // Frame 1 — the claim consumer: graphics samples the baked texture at the
    // imported (pool-tracked) ShaderReadOnly state.
    frame.BeginFrame(1);
    RGTexture baked1 = frame.ImportPersistentTexture("Exp.Baked", bakeDesc);
    RGTexture color1 = frame.CreateTexture("Exp.Color", ColorDesc());
    frame.AddPass("Exp.WorldSample", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.AttachColor(0, color1, {.Load = RGLoadOp::Clear});
                      p.Read(baked1, RGTextureRead::Sampled);
                  },
                  [](RGContext&) {});
    frame.MarkOutput(color1);
    frame.Execute();
    dev->WaitForIdle();

    if (validationActive)
    {
        const ValidationStats stats = dev->GetValidationStats();
        EXPECT_EQ(stats.ErrorCount, 0u) << VuidSummary(stats);
    }
}

// Floating-window close path: destroying the graph right after Execute — with
// GPU work still in flight — must drain its own timelines first (destroying a
// semaphore the GPU still signals is a device-loss class bug). Run under the
// validation layer so an in-use destroy would surface.
TEST(RGRecord, DestructionRightAfterExecuteDrainsOwnWork)
{
    auto dev = MakeDevice(/*debugLayer=*/true);
    if (!dev)
        GTEST_SKIP() << "no validation-layer device available";
    FramePools pools(dev.get());
    {
        RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        BuildAndExecuteFrame(frame, 0);
        // NO WaitForIdle — ~RGFrame must wait its own timelines before destroy.
    }
    dev->WaitForIdle(); // device still healthy afterwards
}

// SubmissionToken replaces the old GetSubmissionToken for readback consumers:
// a timeline (semaphore, value) pair pollable without a device stall.
TEST(RGRecord, SubmissionTokenTracksPerQueueCompletion)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap); // per-queue tokens need real queues

    EXPECT_FALSE(frame.SubmissionToken().IsValid()) << "nothing submitted yet";

    BuildAndExecuteFrame(frame, 0); // G/C/G shape: both queues submit
    const auto gfx0 = frame.SubmissionToken(RGQueue::Graphics);
    const auto cmp0 = frame.SubmissionToken(RGQueue::Compute);
    ASSERT_TRUE(gfx0.IsValid());
    ASSERT_TRUE(cmp0.IsValid());
    dev->WaitForIdle();
    EXPECT_EQ(dev->QueryGpuSyncToken(gfx0), IDevice::GpuSyncStatus::Complete);
    EXPECT_EQ(dev->QueryGpuSyncToken(cmp0), IDevice::GpuSyncStatus::Complete);
    EXPECT_TRUE(dev->WaitGpuSyncToken(gfx0, 0)) << "already-signaled wait must not block";

    BuildAndExecuteFrame(frame, 1);
    const auto gfx1 = frame.SubmissionToken(RGQueue::Graphics);
    EXPECT_GT(gfx1.value, gfx0.value) << "tokens advance monotonically across frames";
    dev->WaitForIdle();
}

// The pool can lend the same physical to the next frame before graphics finishes reading it.
// The stub leaves the timelines incomplete. Only reuse of that physical should wait.
TEST(RGRecord, TransientRewriteWaitsForThePreviousGraphicsReader)
{
    for (bool texture : {false, true})
    {
        SCOPED_TRACE(texture ? "texture" : "buffer");
        RenderGraph::Test::RecordStubDevice device;
        FramePools pools(&device);
        RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);

        uint64_t previousReader = 0;
        for (uint64_t i = 0; i < 5; ++i)
        {
            SCOPED_TRACE(i);
            frame.BeginFrame(i);
            const uint32_t size = i == 2 ? 128u : 64u;
            TextureDesc image = ColorDesc(size, size);
            image.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::UnorderedAccess);
            BufferDesc args{};
            args.size = size;
            args.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::Indirect);
            const RGTexture t = texture ? frame.CreateTexture("Image", image) : RGTexture{};
            const RGBuffer b = texture ? RGBuffer{} : frame.CreateBuffer("Args", args);

            frame.AddPass("Beside", 0, [](RGPassBuilder& p) { p.PreventCulling(); }, [](RGContext&) {});
            frame.AddComputePass("Write", 0,
                                 [&](RGPassBuilder& p)
                                 {
                                     p.RequestAsyncCompute();
                                     if (texture)
                                         p.Write(t);
                                     else
                                         p.Write(b);
                                 },
                                 [](RGContext&) {});
            frame.AddPass("Read", 0,
                          [&](RGPassBuilder& p)
                          {
                              if (texture)
                                  p.Read(t);
                              else
                                  p.Read(b, RGBufferRead::Indirect);
                              p.PreventCulling();
                          },
                          [](RGContext&) {});
            uint64_t allocations = 0;
            {
                const GameEngine::Memory::AllocationCountScope window(GameEngine::Memory::CountWindow::ThisThread);
                frame.Execute();
                allocations = window.Count();
            }
            if (i == 4)
            {
                EXPECT_EQ(frame.Stats().PlanReuses, 1u);
                EXPECT_EQ(allocations, 0u);
            }

            const bool recycled = i == 1 || i >= 3;
            ASSERT_EQ(pools.Transient.Allocs(), i < 2 ? 1u : 2u);
            ASSERT_EQ(frame.Graph().Submissions().size(), 3u);
            EXPECT_EQ(ComputeGraphicsWaitValue(frame), recycled ? previousReader : 0u);
            if (i != 2) // The larger allocation belongs to a different pool entry.
                previousReader = frame.Graph().Submissions()[2].SignalValue;
        }
    }
}

// A frame's cross-frame waits come from the timeline values the device has completed, read when
// the frame is planned: once the previous frame's work has finished, its accesses order nothing, so
// the compute work does not wait for the previous frame's graphics work.
TEST(RGRecord, CrossFrameWaitOnCompletedWorkIsDropped)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);

    ExecuteHistoryFrame(frame, 0);
    dev->WaitForIdle();
    ExecuteHistoryFrame(frame, 1);
    ASSERT_EQ(frame.Graph().Submissions().size(), 3u) << "the rewrite runs on the compute queue";
    EXPECT_EQ(ComputeGraphicsWaitValue(frame), 0u)
        << "the rewrite waits for a graphics read the device has already completed";
    dev->WaitForIdle();
}

// The completed values are the device's, never the submitted ones: while the graphics queue is held
// on an external semaphore, the previous frame's graphics read has not finished, so the compute
// rewrite keeps its wait. The hold is released on the transfer queue, which no frame here uses.
TEST(RGRecord, CrossFrameWaitOnUnfinishedWorkIsKept)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    const uint32_t transferFamily = dev->GetTransferQueueFamilyIndex();
    if (transferFamily == dev->GetGraphicsQueueFamilyIndex() || transferFamily == dev->GetComputeQueueFamilyIndex())
        GTEST_SKIP() << "the release needs a transfer queue apart from the graphics and compute queues";
    const SemaphoreHandle hold = dev->CreateTimelineSemaphore(0);
    ASSERT_TRUE(hold.IsValid());
    BufferDesc fillDesc;
    fillDesc.size = 16;
    fillDesc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
    const BufferHandle fillTarget = dev->CreateBuffer(fillDesc);
    ASSERT_TRUE(fillTarget.IsValid());
    auto holdList = dev->CreateCommandList(IDevice::QueueType::Graphics);
    auto releaseList = dev->CreateCommandList(IDevice::QueueType::Transfer);
    ASSERT_TRUE(holdList && releaseList);
    // The fill is a command behind the wait: every later graphics signal is ordered after it.
    holdList->Begin();
    holdList->FillBuffer(fillTarget, 0, fillDesc.size, 0);
    holdList->End();
    releaseList->Begin();
    releaseList->End();
    {
        FramePools pools(dev.get());
        RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);

        ASSERT_TRUE(dev->QueueSubmit(IDevice::QueueType::Graphics, {holdList.get()}, {{hold, 1}}, {}));
        // The graphics queue now waits for the release below: nothing may return before it.
        ExecuteHistoryFrame(frame, 0);
        ExecuteHistoryFrame(frame, 1);
        EXPECT_GT(ComputeGraphicsWaitValue(frame), 0u)
            << "the rewrite does not wait for a graphics read the device has not finished";
        EXPECT_TRUE(dev->QueueSubmit(IDevice::QueueType::Transfer, {releaseList.get()}, {}, {{hold, 1}}));
        dev->WaitForIdle();
    }
    dev->DestroyBuffer(fillTarget);
    dev->DestroySemaphore(hold);
}

namespace
{
// Another graph over the history of ExecuteHistoryFrame: one graphics pass reads it.
void ExecuteHistoryReadFrame(RGFrame& frame, uint64_t frameIndex)
{
    frame.BeginFrame(frameIndex);
    BufferDesc historyDesc;
    historyDesc.size = 16;
    historyDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    RGBuffer history = frame.ImportPersistentBuffer("CrossFrame.History", historyDesc);
    RGTexture color = frame.CreateTexture("CrossFrame.Color", ColorDesc());
    frame.AddPass(
        "CrossFrame.ReadOnly", 0,
        [&](RGPassBuilder& p)
        {
            p.Read(history);
            p.AttachColor(0, color, {.Load = RGLoadOp::Clear});
        },
        [](RGContext&) {});
    frame.MarkOutput(color);
    frame.Execute();
}
} // namespace

// Frames A, B, A: the second A reuses the first A's plan and binds this frame's wait values. While the
// graphics queue is held, it waits for the unfinished reads of the first A and of B; after the
// release, the next A reuses the plan and waits for nothing.
TEST(RGRecord, AReusedPlanWaitsForUnfinishedWorkOfTheFramesBetween)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    const uint32_t transferFamily = dev->GetTransferQueueFamilyIndex();
    if (transferFamily == dev->GetGraphicsQueueFamilyIndex() || transferFamily == dev->GetComputeQueueFamilyIndex())
        GTEST_SKIP() << "the release needs a transfer queue apart from the graphics and compute queues";
    const SemaphoreHandle hold = dev->CreateTimelineSemaphore(0);
    ASSERT_TRUE(hold.IsValid());
    BufferDesc fillDesc;
    fillDesc.size = 16;
    fillDesc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
    const BufferHandle fillTarget = dev->CreateBuffer(fillDesc);
    ASSERT_TRUE(fillTarget.IsValid());
    auto holdList = dev->CreateCommandList(IDevice::QueueType::Graphics);
    auto releaseList = dev->CreateCommandList(IDevice::QueueType::Transfer);
    ASSERT_TRUE(holdList && releaseList);
    holdList->Begin();
    holdList->FillBuffer(fillTarget, 0, fillDesc.size, 0);
    holdList->End();
    releaseList->Begin();
    releaseList->End();
    {
        FramePools pools(dev.get());
        RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);

        // No ASSERT until the release below: returning early leaves the graphics queue held.
        ASSERT_TRUE(dev->QueueSubmit(IDevice::QueueType::Graphics, {holdList.get()}, {{hold, 1}}, {}));
        ExecuteHistoryFrame(frame, 0);
        EXPECT_EQ(frame.Stats().CompiledPlans, 1u);
        ExecuteHistoryReadFrame(frame, 1);
        EXPECT_EQ(frame.Stats().CompiledPlans, 1u);
        ExecuteHistoryFrame(frame, 2);
        EXPECT_EQ(frame.Stats().PlanReuses, 1u) << "the second A does not reuse the plan of the first";
        EXPECT_GT(ComputeGraphicsWaitValue(frame), 0u)
            << "the reused plan does not wait for the graphics reads the device has not finished";
        EXPECT_TRUE(dev->QueueSubmit(IDevice::QueueType::Transfer, {releaseList.get()}, {}, {{hold, 1}}));
        dev->WaitForIdle();

        ExecuteHistoryFrame(frame, 3);
        EXPECT_EQ(frame.Stats().PlanReuses, 1u);
        EXPECT_EQ(ComputeGraphicsWaitValue(frame), 0u) << "the reused plan waits for graphics work that is complete";
        dev->WaitForIdle();
    }
    dev->DestroyBuffer(fillTarget);
    dev->DestroySemaphore(hold);
}

namespace
{
// The parts of a submission that the plan decides; the timeline values are the frame's.
void ExpectSameSubmissionStructure(const RGGraph& reused, const RGGraph& fresh)
{
    ASSERT_EQ(reused.Submissions().size(), fresh.Submissions().size());
    for (size_t s = 0; s < fresh.Submissions().size(); ++s)
    {
        const RGSubmission& a = reused.Submissions()[s];
        const RGSubmission& b = fresh.Submissions()[s];
        EXPECT_EQ(a.Queue, b.Queue) << "submission " << s;
        EXPECT_EQ(a.PhysicalQueue, b.PhysicalQueue) << "submission " << s;
        EXPECT_EQ(a.ScheduledFirst, b.ScheduledFirst) << "submission " << s;
        EXPECT_EQ(a.ScheduledCount, b.ScheduledCount) << "submission " << s;
        EXPECT_EQ(a.AsyncComputeRequester, b.AsyncComputeRequester) << "submission " << s;
        ASSERT_EQ(a.WaitCount, b.WaitCount) << "submission " << s;
        for (uint32_t w = 0; w < a.WaitCount; ++w)
            EXPECT_EQ(a.Waits[w].Queue, b.Waits[w].Queue) << "submission " << s << " wait " << w;
    }
}

void ExpectSamePlan(const RGFrame& reused, const RGFrame& fresh)
{
    EXPECT_EQ(reused.Stats().PlanReuses, 1u);
    EXPECT_EQ(fresh.Stats().CompiledPlans, 1u);
    EXPECT_EQ(reused.Graph().ScheduledOrder(), fresh.Graph().ScheduledOrder());
    EXPECT_EQ(reused.Graph().Barriers(), fresh.Graph().Barriers());
    EXPECT_EQ(reused.Graph().BarrierBatches(), fresh.Graph().BarrierBatches());
    EXPECT_EQ(reused.Graph().BarrierSubmissions(), fresh.Graph().BarrierSubmissions());
    ExpectSameSubmissionStructure(reused.Graph(), fresh.Graph());
    EXPECT_EQ(reused.Stats().SubmissionsMade, fresh.Stats().SubmissionsMade);
    EXPECT_EQ(reused.Stats().BarrierBatchesEmitted, fresh.Stats().BarrierBatchesEmitted);
    EXPECT_EQ(reused.Stats().BarriersEmitted, fresh.Stats().BarriersEmitted);
}
} // namespace

// An async-compute frame that reuses its plan has the barriers and submissions of a fresh compile
// of the same declaration (on a device with no driver).
TEST(RGRecord, AReusedAsyncComputePlanEqualsAFreshCompile)
{
    RenderGraph::Test::RecordStubDevice device;
    FramePools reusedPools(&device);
    FramePools freshPools(&device);
    RGFrame reused(&device, &reusedPools.Persistent, &reusedPools.Transient, &reusedPools.Ring);
    RGFrame fresh(&device, &freshPools.Persistent, &freshPools.Transient, &freshPools.Ring);
    reused.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);
    fresh.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);

    BuildAndExecuteFrame(reused, 0);
    BuildAndExecuteFrame(reused, 1);
    // Give both pools the same unfinished work. A different first phase forces a new plan
    // for the second frame without changing the physical resources or their queue history.
    BuildAndExecuteFrame(fresh, 0, /*depthPhase=*/-1);
    BuildAndExecuteFrame(fresh, 1);
    ASSERT_GT(fresh.Graph().Submissions().size(), 2u) << "the cull pass does not run on the compute queue";
    ExpectSamePlan(reused, fresh);
}

// Class pin (instance 1 of "absence of a sync token reads as completion"): a queue
// that submitted nothing this frame mints no token, and the device must answer
// Unknown for it — never Complete. A reuse gate stamped with the per-queue tokens
// of a frame (the transient pool's fix direction) would otherwise read "the compute
// queue never ran" as "the compute queue finished", which is the same fail-open
// shape as an unarmed frame fence short-circuiting to "waited".
TEST(RGRecord, AbsentQueueSubmissionTokenIsUnknownNotComplete)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);

    // Before any submission every queue's token is absent.
    const auto preCompute = frame.SubmissionToken(RGQueue::Compute);
    ASSERT_FALSE(preCompute.IsValid()) << "nothing submitted yet";
    EXPECT_EQ(dev->QueryGpuSyncToken(preCompute), IDevice::GpuSyncStatus::Unknown)
        << "an absent token is absence of information, not proof of completion";
    EXPECT_FALSE(dev->WaitGpuSyncToken(preCompute, 0))
        << "waiting an absent token must not report success";

    // Positive companion: the same device answers Complete for a token it CAN
    // observe, so the Unknown above is a real verdict and not a dead instrument.
    BuildAndExecuteFrame(frame, 0);
    const auto gfx = frame.SubmissionToken(RGQueue::Graphics);
    ASSERT_TRUE(gfx.IsValid());
    dev->WaitForIdle();
    EXPECT_EQ(dev->QueryGpuSyncToken(gfx), IDevice::GpuSyncStatus::Complete);
}

// A cross-queue consumer barrier must NOT replay the
// producer's stage mask (invalid on the consuming queue — the timeline wait
// provides ordering); the recorded source scope is a minimal mask valid on
// the consumer. This is the rule the record loop applies to every barrier
// whose SrcQueue differs from the submission's queue (G→C sampled depth).
TEST(RGRecord, CrossQueueConsumerSrcScopeIsConsumerQueueValid)
{
    uint64_t stage = 0, access = 0;

    CrossQueueConsumerSrcScope(RGQueue::Compute, stage, access);
    EXPECT_EQ(stage, static_cast<uint64_t>(PipelineStageMask::ComputeShader))
        << "graphics producer stages must not leak onto the compute queue";
    EXPECT_EQ(access, static_cast<uint64_t>(ResourceAccessMask::ShaderRead));
    EXPECT_EQ(stage & (static_cast<uint64_t>(PipelineStageMask::GraphicsFragment) |
                       static_cast<uint64_t>(PipelineStageMask::GraphicsColor) |
                       static_cast<uint64_t>(PipelineStageMask::GraphicsDepth) |
                       static_cast<uint64_t>(PipelineStageMask::GraphicsVertex)),
              0u);

    CrossQueueConsumerSrcScope(RGQueue::Graphics, stage, access);
    EXPECT_EQ(stage, static_cast<uint64_t>(PipelineStageMask::GraphicsFragment));
    EXPECT_EQ(access, static_cast<uint64_t>(ResourceAccessMask::ShaderRead));
    EXPECT_EQ(stage & static_cast<uint64_t>(PipelineStageMask::ComputeShader), 0u);

    // Transfer queues accept neither shader stages nor shader accesses.
    CrossQueueConsumerSrcScope(RGQueue::Transfer, stage, access);
    EXPECT_EQ(stage, static_cast<uint64_t>(PipelineStageMask::Transfer));
    EXPECT_EQ(access, static_cast<uint64_t>(ResourceAccessMask::TransferRead));
}

// The per-layer cascade contract at the RECORDING level: a sub-range
// AttachDepth must reach the backend as a custom attachment view. The
// declaration-level Attachments() recs cannot prove this — barrier gen
// tracked per-cell correctly while the recorded pass silently bound a
// default whole-array view and every cascade rendered into layer 0.
TEST(RGRecord, SubRangeAttachReachesTheBackendAsACustomView)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    TextureDesc arrayDesc = DepthDesc();
    arrayDesc.arrayLayers = 4;
    RGTexture shadowArr = frame.ImportPersistentTexture("Rec.ShadowArr", arrayDesc);
    RGTexture color = frame.CreateTexture("Rec.Color", ColorDesc());

    RenderGraph::RGPass cascade0{};
    RenderGraph::RGPass cascade2{};
    cascade0 = frame.AddPass("Cascade0", 0,
                             [&](RGPassBuilder& p)
                             {
                                 p.AttachDepth(shadowArr,
                                               {.Load = RGLoadOp::Clear, .Clear = {.Depth = 0.0f}},
                                               RGDepthAccess::ReadWrite,
                                               RGRange{.BaseLayer = 0, .LayerCount = 1});
                             },
                             [](RGContext&) {});
    cascade2 = frame.AddPass("Cascade2", 0,
                             [&](RGPassBuilder& p)
                             {
                                 p.AttachDepth(shadowArr,
                                               {.Load = RGLoadOp::Clear, .Clear = {.Depth = 0.0f}},
                                               RGDepthAccess::ReadWrite,
                                               RGRange{.BaseLayer = 2, .LayerCount = 1});
                             },
                             [](RGContext&) {});
    frame.AddPass("World", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.AttachColor(0, color, {.Load = RGLoadOp::Clear});
                      p.Read(shadowArr, RGTextureRead::Sampled);
                  },
                  [](RGContext&) {});
    frame.MarkOutput(color);
    frame.Execute();
    dev->WaitForIdle();

    // Recover each pass's contiguous attachment range, then assert the EXACT
    // desc handed to the backend.
    auto descFor = [&](RGPassId pass, RenderPassDesc& out)
    {
        const auto& atts = frame.Attachments();
        uint32_t first = 0, count = 0;
        for (uint32_t i = 0; i < atts.size(); ++i)
        {
            if (atts[i].Pass != pass)
                continue;
            if (count == 0)
                first = i;
            ++count;
        }
        ASSERT_GT(count, 0u);
        frame.BuildRenderPassDesc(first, count, out);
    };

    RenderPassDesc d0{};
    descFor(cascade0.Id, d0);
    ASSERT_TRUE(d0.useDepthView) << "layer-0 single-layer attach of a 4-layer array IS a sub-range";
    EXPECT_EQ(d0.depthViewDesc.baseLayer, 0u);
    EXPECT_EQ(d0.depthViewDesc.layerCount, 1u);
    EXPECT_EQ(d0.depthViewDesc.aspect, TextureAspect::Depth);
    EXPECT_EQ(d0.depthViewDesc.viewType, TextureViewType::View2D);

    RenderPassDesc d2{};
    descFor(cascade2.Id, d2);
    ASSERT_TRUE(d2.useDepthView);
    EXPECT_EQ(d2.depthViewDesc.baseLayer, 2u) << "cascade 2 must NOT render into layer 0";
    EXPECT_EQ(d2.depthViewDesc.layerCount, 1u);

    // Whole-resource attaches keep the default view (no spurious custom views).
    RenderPassDesc dw{};
    {
        const auto& atts = frame.Attachments();
        for (uint32_t i = 0; i < atts.size(); ++i)
        {
            if (atts[i].Tex == color.Id)
            {
                frame.BuildRenderPassDesc(i, 1, dw);
                break;
            }
        }
    }
    EXPECT_FALSE(dw.useColorView[0]) << "whole-resource attach needs no custom view";
}

// Declared access is what the barriers are derived from, so the RECORDED ops
// must not exceed it. A read-only depth attach declares a DepthRead and no
// write; a StoreOp::Store there is a DEPTH_STENCIL_ATTACHMENT_WRITE at
// LATE_FRAGMENT_TESTS performed by vkCmdEndRendering that no declared access
// covers, and the next depth writer's barrier — built from a read-only producer
// scope (see the RGBarrier twin) — carries only DEPTH_STENCIL_ATTACHMENT_READ
// in its source scope. That is the every-frame WAW the editor's game view hit
// between the world pass and the phase-B depth recover pass.
TEST(RGRecord, ReadOnlyDepthAttachRecordsNoStore)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    RGTexture depth = frame.CreateTexture("RO.Depth", DepthDesc());
    RGTexture color = frame.CreateTexture("RO.Color", ColorDesc());

    const RenderGraph::RGPass prepass =
        frame.AddPass("Prepass", 0,
                      [&](RGPassBuilder& p)
                      { p.AttachDepth(depth, {.Load = RGLoadOp::Clear, .Clear = {.Depth = 0.0f}}); },
                      [](RGContext&) {});
    // Store is spelled out exactly as the world pass spells it: the attach, not
    // the caller, is what has to drop it.
    const RenderGraph::RGPass world =
        frame.AddPass("World", 0,
                      [&](RGPassBuilder& p)
                      {
                          p.AttachColor(0, color, {.Load = RGLoadOp::Clear});
                          p.AttachDepth(depth, {.Load = RGLoadOp::Load, .Store = RGStoreOp::Store},
                                        RGDepthAccess::ReadOnly);
                      },
                      [](RGContext&) {});
    frame.MarkOutput(color);
    frame.Execute();
    dev->WaitForIdle();

    auto descFor = [&](RGPassId pass, RenderPassDesc& out)
    {
        const auto& atts = frame.Attachments();
        uint32_t first = 0, count = 0;
        for (uint32_t i = 0; i < atts.size(); ++i)
        {
            if (atts[i].Pass != pass)
                continue;
            if (count == 0)
                first = i;
            ++count;
        }
        ASSERT_GT(count, 0u);
        frame.BuildRenderPassDesc(first, count, out);
    };

    RenderPassDesc worldDesc{};
    descFor(world.Id, worldDesc);
    EXPECT_TRUE(worldDesc.depthReadOnly);
    EXPECT_EQ(worldDesc.depthStoreOp, RenderPassDesc::StoreOp::None)
        << "a read-only depth attach must record no attachment write";
    EXPECT_EQ(worldDesc.stencilStoreOp, RenderPassDesc::StoreOp::None)
        << "read-only covers both aspects of a combined-format target";

    // The declaration-level rec carries it too, and a depth-WRITING attach is
    // untouched — the rule is scoped to read-only, not to depth.
    const RGAttachmentRec* worldDepth = nullptr;
    const RGAttachmentRec* prepassDepth = nullptr;
    for (const RGAttachmentRec& rec : frame.Attachments())
    {
        if (!rec.IsDepth)
            continue;
        if (rec.Pass == world.Id)
            worldDepth = &rec;
        else if (rec.Pass == prepass.Id)
            prepassDepth = &rec;
    }
    ASSERT_NE(worldDepth, nullptr);
    ASSERT_NE(prepassDepth, nullptr);
    EXPECT_EQ(worldDepth->Ops.Store, RGStoreOp::None);
    EXPECT_EQ(prepassDepth->Ops.Store, RGStoreOp::Store);

    RenderPassDesc prepassDesc{};
    descFor(prepass.Id, prepassDesc);
    EXPECT_FALSE(prepassDesc.depthReadOnly);
    EXPECT_EQ(prepassDesc.depthStoreOp, RenderPassDesc::StoreOp::Store);
}

// The record step copies an attachment's clear color into the backend's render pass
// description in RGBA order. Four different channels show a swap.
TEST(RGRecord, ClearColorReachesTheBackendInChannelOrder)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    RGTexture color = frame.CreateTexture("ClearOrder.Color", ColorDesc());
    frame.AddPass("ClearOrder", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.AttachColor(0, color,
                                    {.Load = RGLoadOp::Clear, .Clear = {.Color = {0.1f, 0.2f, 0.3f, 0.4f}}});
                  },
                  [](RGContext&) {});
    frame.MarkOutput(color);
    frame.Execute();
    dev->WaitForIdle();

    ASSERT_EQ(frame.Attachments().size(), 1u);
    RenderPassDesc desc{};
    frame.BuildRenderPassDesc(0, 1, desc);
    EXPECT_TRUE(desc.clearColor[0]);
    EXPECT_EQ(desc.clearColorValue[0].r, 0.1f);
    EXPECT_EQ(desc.clearColorValue[0].g, 0.2f);
    EXPECT_EQ(desc.clearColorValue[0].b, 0.3f);
    EXPECT_EQ(desc.clearColorValue[0].a, 0.4f);
}

// A default render pass description clears RT0 to opaque blue and RT1-7 to transparent
// black. ColorLinear{} has alpha 1, so each default is written out in full.
TEST(RGRecord, DefaultClearColorsAreBlueThenTransparentBlack)
{
    const RenderPassDesc desc{};
    EXPECT_EQ(desc.clearColorValue[0], GameEngine::ColorLinear(0.0f, 0.0f, 1.0f, 1.0f));
    for (uint32_t target = 1; target < 8; ++target)
        EXPECT_EQ(desc.clearColorValue[target], GameEngine::ColorLinear(0.0f, 0.0f, 0.0f, 0.0f)) << "RT" << target;
}

namespace
{
// A pool of job workers and the fork that RGFrame::SetRecordParallel takes, as the engine's
// ConnectRecordWorkers sets it: each body runs as a job, and the calling thread joins in.
struct RecordWorkers
{
    JobSystem::WorkStealingThreadPool Pool{3};
    std::atomic<uint32_t> Forks{0};

    RGFrame::RecordParallelFn Fork()
    {
        return [this](uint32_t count, GameEngine::FunctionRef<void(uint32_t)> body)
        {
            Forks.fetch_add(1, std::memory_order_relaxed);
            JobSystem::ParallelFor(&Pool, count, [body](size_t i) { body(static_cast<uint32_t>(i)); });
        };
    }
};

// The passes of DeclareWorkerFrame in scheduled order. Odd passes may record on a worker.
constexpr uint32_t kWorkerFramePasses = 4;

// What the passes of DeclareWorkerFrame saw while they recorded.
struct WorkerFrameSeen
{
    const CommandList* Lists[kWorkerFramePasses] = {};
    // The textures that passes 1 and 3 sample, as written by the inline pass before each.
    TextureHandle SampledByWorkerPass[2];
};

// One graphics submission: Inline0 -> Worker1 -> Inline2 -> Worker3. Each worker pass samples the
// color of the inline pass before it, so each has a barrier of its own. Worker1 loads Color1, which
// Inline0 writes. Worker1 writes depth and Worker3 attaches it read-only, which records a depth
// barrier for Worker3 as well. Color1 has a format of its own, so it keeps its texture each frame.
// Returns Worker1's output so a compute pass can read it alongside the remaining graphics passes.
// The pass at `idlePass` in scheduled order is idle (RGPassBuilder::Idle); kWorkerFramePasses: none.
RGTexture DeclareWorkerFrame(RGFrame& frame, uint64_t frameIndex, WorkerFrameSeen& seen,
                             uint32_t idlePass = kWorkerFramePasses)
{
    auto idleIf = [idlePass](RGPassBuilder& p, uint32_t pass)
    {
        if (pass == idlePass)
            p.Idle();
    };
    frame.BeginFrame(frameIndex);
    TextureDesc loadedDesc = ColorDesc();
    loadedDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    const RGTexture color0 = frame.CreateTexture("Workers.Color0", ColorDesc());
    const RGTexture color1 = frame.CreateTexture("Workers.Color1", loadedDesc);
    const RGTexture color2 = frame.CreateTexture("Workers.Color2", ColorDesc());
    const RGTexture color3 = frame.CreateTexture("Workers.Color3", ColorDesc());
    const RGTexture depth = frame.CreateTexture("Workers.Depth", DepthDesc());

    frame.AddPass("Workers.Inline0", 0,
                  [&](RGPassBuilder& p)
                  {
                      idleIf(p, 0);
                      p.AttachColor(0, color0, {.Load = RGLoadOp::Clear});
                      p.AttachColor(1, color1, {.Load = RGLoadOp::Clear});
                  },
                  [&seen, color0](RGContext& ctx)
                  {
                      seen.Lists[0] = ctx.Cmd;
                      seen.SampledByWorkerPass[0] = ctx.GetTexture(color0);
                  });
    frame.AddPass("Workers.Worker1", 0,
                  [&](RGPassBuilder& p)
                  {
                      idleIf(p, 1);
                      p.AllowRecordOnWorker(RGFrame::kMinWorkerPassDraws);
                      p.Read(color0);
                      p.AttachColor(0, color1, {.Load = RGLoadOp::Load});
                      p.AttachDepth(depth, {.Load = RGLoadOp::Clear, .Clear = {.Depth = 0.0f}});
                  },
                  [&seen](RGContext& ctx) { seen.Lists[1] = ctx.Cmd; });
    frame.AddPass("Workers.Inline2", 0,
                  [&](RGPassBuilder& p)
                  {
                      idleIf(p, 2);
                      p.Read(color1);
                      p.AttachColor(0, color2, {.Load = RGLoadOp::Clear});
                  },
                  [&seen, color2](RGContext& ctx)
                  {
                      seen.Lists[2] = ctx.Cmd;
                      seen.SampledByWorkerPass[1] = ctx.GetTexture(color2);
                  });
    frame.AddPass("Workers.Worker3", 0,
                  [&](RGPassBuilder& p)
                  {
                      idleIf(p, 3);
                      p.AllowRecordOnWorker(RGFrame::kMinWorkerPassDraws);
                      p.Read(color2);
                      p.AttachColor(0, color3, {.Load = RGLoadOp::Clear});
                      p.AttachDepth(depth, {.Load = RGLoadOp::Load}, RGDepthAccess::ReadOnly);
                  },
                  [&seen](RGContext& ctx) { seen.Lists[3] = ctx.Cmd; });
    frame.MarkOutput(color3);
    return color1;
}

std::unique_ptr<GameEngine::Tests::RecordingVulkanDevice> MakeRecordingDevice(bool debugLayer)
{
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableDynamicRendering = true;
    desc.enableSwapchain = false;
    desc.enableDebugLayer = debugLayer;
    auto device = std::make_unique<GameEngine::Tests::RecordingVulkanDevice>();
    if (!device->Initialize(desc))
        return nullptr;
    return device;
}

// The barrier batches of `log` that hold a barrier on `texture`.
std::vector<const GameEngine::Tests::RecordedBarrierBatch*> BatchesOn(const GameEngine::Tests::FrameRecordLog& log,
                                                                       TextureHandle texture)
{
    std::vector<const GameEngine::Tests::RecordedBarrierBatch*> batches;
    for (const GameEngine::Tests::RecordedBarrierBatch& batch : log.BarrierBatches)
        for (const ResourceBarrier& barrier : batch.Barriers)
            if (barrier.type == ResourceBarrier::Texture && barrier.textureHandle == texture)
            {
                batches.push_back(&batch);
                break;
            }
    return batches;
}
} // namespace

// A pass fills a buffer that a draw reads as a uniform block. The barrier between them must name the uniform read: a
// shader read makes the write visible to storage and sampled reads only.
TEST(RGRecord, AUniformReadIsRecordedAsAUniformRead)
{
    auto device = MakeRecordingDevice(/*debugLayer=*/false);
    if (!device)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(device.get());
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);
    BufferDesc desc{};
    desc.size = 256;
    desc.usage = static_cast<uint32_t>(BufferUsage::Uniform | BufferUsage::Storage | BufferUsage::TransferDst);
    const RGBuffer constants = frame.CreateBuffer("Constants", desc);
    const auto recordNothing = [](RGContext&) {};
    frame.AddPass("Fill", PassPhase::kEarlySetup, [&](RGPassBuilder& p)
                  { p.Write(constants, RGBufferWrite::CopyDst); }, recordNothing);
    BufferHandle physical;
    frame.AddPass(
        "Read", PassPhase::kEarlySetup,
        [&](RGPassBuilder& p)
        {
            p.Read(constants, RGBufferRead::Uniform);
            p.PreventCulling();
        },
        [&](RGContext& c)
        { physical = c.GetBuffer(constants); });
    frame.Execute();
    device->WaitForIdle();

    uint64_t readAccess = 0;
    for (const GameEngine::Tests::RecordedBarrierBatch& batch : device->Log.BarrierBatches)
        for (const ResourceBarrier& barrier : batch.Barriers)
            if (barrier.type == ResourceBarrier::Buffer && barrier.bufferHandle == physical &&
                barrier.srcAccessMask == static_cast<uint64_t>(ResourceAccessMask::TransferWrite))
                readAccess |= barrier.dstAccessMask;
    EXPECT_EQ(readAccess, static_cast<uint64_t>(ResourceAccessMask::UniformRead));
}

// A frame whose passes record on workers and that reuses its plan has the barriers, submissions and
// worker lists of a fresh compile of the same declaration (on a device with no driver).
TEST(RGRecord, AReusedPlanWithWorkerPassesEqualsAFreshCompile)
{
    RenderGraph::Test::RecordStubDevice device;
    FramePools reusedPools(&device);
    FramePools freshPools(&device);
    RecordWorkers workers;
    RGFrame reused(&device, &reusedPools.Persistent, &reusedPools.Transient, &reusedPools.Ring);
    RGFrame fresh(&device, &freshPools.Persistent, &freshPools.Transient, &freshPools.Ring);
    reused.SetRecordParallel(workers.Fork());
    fresh.SetRecordParallel(workers.Fork());

    WorkerFrameSeen seen;
    DeclareWorkerFrame(reused, 0, seen);
    reused.Execute();
    DeclareWorkerFrame(reused, 1, seen);
    const uint32_t forksBefore = workers.Forks.load();
    reused.Execute();
    const uint32_t reusedForks = workers.Forks.load() - forksBefore;
    DeclareWorkerFrame(fresh, 1, seen);
    fresh.Execute();
    EXPECT_EQ(reusedForks, 1u) << "the reused frame did not record its worker passes on workers";
    EXPECT_EQ(workers.Forks.load() - forksBefore - reusedForks, 1u);
    ExpectSamePlan(reused, fresh);
}

// A build that a pass asks for in its record is counted under that pass, on the frame thread and on a record worker.
TEST(RGRecord, ABuildDuringARecordIsCountedUnderItsPass)
{
    auto device = MakeRecordingDevice(/*debugLayer=*/false);
    if (!device)
        GTEST_SKIP() << "no headless device available";
    if (!device->GetCapabilities().supportsPassRecordingOnWorkers)
        GTEST_SKIP() << "the device cannot record passes on workers (no dynamic rendering)";
    FramePools pools(device.get());
    RecordWorkers workers;
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetRecordParallel(workers.Fork());
    frame.BeginFrame(0);
    const uint64_t before = FramePipelineWork::Read().Builds;

    const std::vector<std::string> names = {"Count.Inline", "Count.Worker0", "Count.Worker1"};
    for (const std::string& name : names)
    {
        const RGTexture color = frame.CreateTexture(name.c_str(), ColorDesc());
        const bool onWorker = name != names[0];
        frame.AddPass(
            name.c_str(), 0,
            [&](RGPassBuilder& p)
            {
                if (onWorker)
                    p.AllowRecordOnWorker(RGFrame::kMinWorkerPassDraws);
                p.AttachColor(0, color, {.Load = RGLoadOp::Clear});
            },
            [](RGContext&) { FramePipelineWork::CountBuild("Probe", 1.0, FramePipelineWork::BuildKind::Waited); });
        frame.MarkOutput(color);
    }
    frame.Execute();
    device->WaitForIdle();

    const FramePipelineWork::Counts counts = FramePipelineWork::Read();
    ASSERT_EQ(counts.Builds, before + names.size());
    std::vector<std::string> counted;
    for (size_t build = counts.RecentBuilds.size() - names.size(); build < counts.RecentBuilds.size(); ++build)
        counted.push_back(counts.RecentBuilds[build].Pass);
    std::ranges::sort(counted);
    EXPECT_EQ(counted, names);
    EXPECT_EQ(workers.Forks.load(), 1u) << "positive control: two passes recorded on workers";
}

// With record workers set, each pass that may record on a worker records into its own command
// list, and one QueueSubmit takes the lists in scheduled order: the inline list of Inline0, the
// list of Worker1, a new inline list for Inline2, the list of Worker3. Two frames record with no
// validation error. In the second frame the device's whole-image layout of Color1 is the sampled
// layout of the first frame, so Worker1's list must take the attachment layouts from the graph.
TEST(RGRecord, WorkerPassesSubmitTheirOwnListsInScheduledOrder)
{
    DisarmValidationAssert();
    auto device = MakeRecordingDevice(/*debugLayer=*/true);
    if (!device)
        GTEST_SKIP() << "no headless device available";
    if (!device->GetCapabilities().supportsPassRecordingOnWorkers)
        GTEST_SKIP() << "the device cannot record passes on workers (no dynamic rendering)";
    const bool validationActive = device->GetValidationStats().Enabled;
    device->ResetValidationStats();
    FramePools pools(device.get());
    RecordWorkers workers;
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetRecordParallel(workers.Fork());

    constexpr uint32_t kFrames = 2;
    for (uint32_t frameIndex = 0; frameIndex < kFrames; ++frameIndex)
    {
        WorkerFrameSeen seen;
        DeclareWorkerFrame(frame, frameIndex, seen);
        frame.Execute();
        device->WaitForIdle();

        ASSERT_EQ(device->Log.Submissions.size(), frameIndex + 1u) << "one submission per frame";
        for (uint32_t pass = 0; pass < kWorkerFramePasses; ++pass)
            EXPECT_NE(seen.Lists[pass], nullptr) << "frame " << frameIndex << ": pass " << pass << " did not record";
        const std::vector<const CommandList*> expected(std::begin(seen.Lists), std::end(seen.Lists));
        EXPECT_EQ(device->Log.Submissions[frameIndex], expected)
            << "frame " << frameIndex << ": inline, worker, inline, worker in scheduled order";
        for (uint32_t a = 0; a < kWorkerFramePasses; ++a)
            for (uint32_t b = a + 1; b < kWorkerFramePasses; ++b)
                EXPECT_NE(seen.Lists[a], seen.Lists[b])
                    << "frame " << frameIndex << ": passes " << a << " and " << b << " share a list";
    }
    EXPECT_EQ(workers.Forks.load(), kFrames) << "one fork for the one submission of each frame";
    if (!validationActive)
        GTEST_SKIP() << "validation layer not present: the lists are asserted, the layout verdict is unavailable";
    const ValidationStats stats = device->GetValidationStats();
    EXPECT_EQ(stats.ErrorCount, 0u) << VuidSummary(stats);
}

// The barriers of a pass that records on a worker are on the inline list before its own list,
// so they run before the pass. Its own list holds none of them.
TEST(RGRecord, WorkerPassBarriersRecordOnThePrecedingInlineList)
{
    auto device = MakeRecordingDevice(/*debugLayer=*/false);
    if (!device)
        GTEST_SKIP() << "no headless device available";
    if (!device->GetCapabilities().supportsPassRecordingOnWorkers)
        GTEST_SKIP() << "the device cannot record passes on workers (no dynamic rendering)";
    FramePools pools(device.get());
    RecordWorkers workers;
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetRecordParallel(workers.Fork());

    WorkerFrameSeen seen;
    DeclareWorkerFrame(frame, 0, seen);
    frame.Execute();
    device->WaitForIdle();

    for (uint32_t worker = 0; worker < 2; ++worker)
    {
        const CommandList* inlineBefore = seen.Lists[worker * 2];
        const auto batches = BatchesOn(device->Log, seen.SampledByWorkerPass[worker]);
        ASSERT_FALSE(batches.empty()) << "no barrier on the texture that worker pass " << worker * 2 + 1 << " samples";
        EXPECT_EQ(batches.back()->List, inlineBefore)
            << "the sampling barrier of worker pass " << worker * 2 + 1 << " is not on the inline list before it";
    }
    for (const GameEngine::Tests::RecordedBarrierBatch& batch : device->Log.BarrierBatches)
    {
        EXPECT_NE(batch.List, seen.Lists[1]) << "a worker list recorded a barrier";
        EXPECT_NE(batch.List, seen.Lists[3]) << "a worker list recorded a barrier";
    }
}

namespace
{
// What the passes of DeclareLayerAfterWorkerFrame saw while they recorded.
struct LayerFrameSeen
{
    const CommandList* BeforeWorker = nullptr;
    const CommandList* AfterWorker = nullptr;
    TextureHandle Layered;
};

// Inline0 -> Worker1 -> Inline2 -> Inline3. Inline0 clears layer 0 of a two-layer target and
// Inline2 clears layer 1. The first touch of each layer records on the list of Inline0 (the
// submission's first-touch batch), so the list of Inline2 has no barrier into its attachment.
// Inline3 samples both layers: one barrier on the whole target sets the device's image layout.
void DeclareLayerAfterWorkerFrame(RGFrame& frame, uint64_t frameIndex, LayerFrameSeen& seen)
{
    frame.BeginFrame(frameIndex);
    TextureDesc layeredDesc = ColorDesc();
    layeredDesc.arrayLayers = 2;
    const RGTexture layered = frame.CreateTexture("Layers.Target", layeredDesc);
    const RGTexture beforeWorker = frame.CreateTexture("Layers.BeforeWorker", ColorDesc());
    const RGTexture ofWorker = frame.CreateTexture("Layers.OfWorker", ColorDesc());
    const RGTexture output = frame.CreateTexture("Layers.Output", ColorDesc());

    frame.AddPass("Layers.Inline0", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.AttachColor(0, layered, {.Load = RGLoadOp::Clear}, RGRange{.BaseLayer = 0, .LayerCount = 1});
                      p.AttachColor(1, beforeWorker, {.Load = RGLoadOp::Clear});
                  },
                  [&seen, layered](RGContext& ctx)
                  {
                      seen.BeforeWorker = ctx.Cmd;
                      seen.Layered = ctx.GetTexture(layered);
                  });
    frame.AddPass("Layers.Worker1", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.AllowRecordOnWorker(RGFrame::kMinWorkerPassDraws);
                      p.Read(beforeWorker);
                      p.AttachColor(0, ofWorker, {.Load = RGLoadOp::Clear});
                  },
                  [](RGContext&) {});
    frame.AddPass("Layers.Inline2", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.Read(ofWorker);
                      p.AttachColor(0, layered, {.Load = RGLoadOp::Clear}, RGRange{.BaseLayer = 1, .LayerCount = 1});
                  },
                  [&seen](RGContext& ctx) { seen.AfterWorker = ctx.Cmd; });
    frame.AddPass("Layers.Inline3", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.Read(layered);
                      p.AttachColor(0, output, {.Load = RGLoadOp::Clear});
                  },
                  [](RGContext&) {});
    frame.MarkOutput(output);
}
} // namespace

// The inline list after a worker list continues the layout record of the inline list before it.
// Inline2 attaches layer 1, whose layout only the list of Inline0 records. Without that record,
// BeginRenderPass reads the device's whole-image layout, which in the second frame is the sampled
// layout of the first frame, and records a transition from it. Two frames validate clean.
TEST(RGRecord, AnInlineListAfterAWorkerListKeepsTheLayerLayoutsOfTheListBefore)
{
    DisarmValidationAssert();
    auto device = MakeRecordingDevice(/*debugLayer=*/true);
    if (!device)
        GTEST_SKIP() << "no headless device available";
    if (!device->GetCapabilities().supportsPassRecordingOnWorkers)
        GTEST_SKIP() << "the device cannot record passes on workers (no dynamic rendering)";
    const bool validationActive = device->GetValidationStats().Enabled;
    device->ResetValidationStats();
    FramePools pools(device.get());
    RecordWorkers workers;
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetRecordParallel(workers.Fork());
    RGFrameTestAccess::RecordEveryAllowedPassOnWorkers(frame); // Worker1 is the one worker pass of the frame

    constexpr uint32_t kFrames = 2;
    for (uint32_t frameIndex = 0; frameIndex < kFrames; ++frameIndex)
    {
        device->Log.Clear();
        LayerFrameSeen seen;
        DeclareLayerAfterWorkerFrame(frame, frameIndex, seen);
        frame.Execute();
        device->WaitForIdle();

        ASSERT_NE(seen.AfterWorker, nullptr) << "frame " << frameIndex << ": Inline2 did not record";
        ASSERT_NE(seen.AfterWorker, seen.BeforeWorker)
            << "frame " << frameIndex << ": Inline2 did not record on a new inline list after the worker list";
        for (const GameEngine::Tests::RecordedBarrierBatch& batch : device->Log.BarrierBatches)
            for (const ResourceBarrier& barrier : batch.Barriers)
                EXPECT_FALSE(batch.List == seen.AfterWorker && barrier.type == ResourceBarrier::Texture &&
                             barrier.textureHandle == seen.Layered &&
                             barrier.stateAfter == ResourceState::RenderTarget)
                    << "frame " << frameIndex << ": the list of Inline2 has a barrier into its attachment";
    }
    EXPECT_EQ(workers.Forks.load(), kFrames) << "Worker1 did not record on a worker in each frame";
    if (!validationActive)
        GTEST_SKIP() << "validation layer not present: the lists are asserted, the layout verdict is unavailable";
    const ValidationStats stats = device->GetValidationStats();
    EXPECT_EQ(stats.ErrorCount, 0u) << VuidSummary(stats);
}

namespace
{
// Every pass of a DeclareWorkerFrame frame recorded into one list.
bool AllPassesInOneList(const WorkerFrameSeen& seen)
{
    for (const CommandList* list : seen.Lists)
        if (list == nullptr || list != seen.Lists[0])
            return false;
    return true;
}

// A Vulkan device that reports no recording of passes on workers, as Metal and WebGPU do.
class DeviceWithoutWorkerRecording final : public VulkanDevice
{
  public:
    const RenderingDeviceCapabilities& GetCapabilities() const override
    {
        m_Reported = VulkanDevice::GetCapabilities();
        m_Reported.supportsPassRecordingOnWorkers = false;
        return m_Reported;
    }

  private:
    mutable RenderingDeviceCapabilities m_Reported;
};

// Runs `frames` DeclareWorkerFrame frames from `first` and returns the heap allocations of their
// Execute calls, on every thread.
uint64_t CountExecuteAllocations(IDevice& dev, RGFrame& frame, uint64_t first, uint64_t frames)
{
    WorkerFrameSeen seen;
    uint64_t allocations = 0;
    for (uint64_t frameIndex = first; frameIndex < first + frames; ++frameIndex)
    {
        DeclareWorkerFrame(frame, frameIndex, seen);
        const GameEngine::Memory::AllocationCountScope window(GameEngine::Memory::CountWindow::Process);
        frame.Execute();
        allocations += window.Count();
        dev.WaitForIdle();
    }
    return allocations;
}

// A fork that runs body i on thread i % kThreads of its own and joins them. A thread allocates
// its command pool and buffers the first time it records a pass. A job pool gives a pass to any
// of its threads, so that first time can come at any frame; here it comes in the first frame.
class PinnedRecordThreads
{
  public:
    static constexpr uint32_t kThreads = 2;
    std::atomic<uint32_t> Forks{0};

    PinnedRecordThreads()
    {
        for (uint32_t thread = 0; thread < kThreads; ++thread)
            m_Threads[thread] = std::thread(&PinnedRecordThreads::Run, this, thread);
    }

    ~PinnedRecordThreads()
    {
        {
            const std::lock_guard<std::mutex> lock(m_Mutex);
            m_Stop = true;
        }
        m_Wake.notify_all();
        for (std::thread& thread : m_Threads)
            thread.join();
    }

    RGFrame::RecordParallelFn Fork()
    {
        return [this](uint32_t count, GameEngine::FunctionRef<void(uint32_t)> body) { Dispatch(count, body); };
    }

  private:
    // `body` lives until Dispatch returns, after every thread has finished with it.
    void Dispatch(uint32_t count, GameEngine::FunctionRef<void(uint32_t)> body)
    {
        Forks.fetch_add(1, std::memory_order_relaxed);
        std::unique_lock<std::mutex> lock(m_Mutex);
        m_Body = &body;
        m_Count = count;
        m_Done = 0;
        ++m_Generation;
        m_Wake.notify_all();
        m_Finished.wait(lock, [this]() { return m_Done == kThreads; });
        m_Body = nullptr;
    }

    void Run(uint32_t thread)
    {
        uint64_t generation = 0;
        std::unique_lock<std::mutex> lock(m_Mutex);
        for (;;)
        {
            m_Wake.wait(lock, [&]() { return m_Stop || m_Generation != generation; });
            if (m_Stop)
                return;
            generation = m_Generation;
            const GameEngine::FunctionRef<void(uint32_t)>* body = m_Body;
            const uint32_t count = m_Count;
            lock.unlock();
            for (uint32_t index = thread; index < count; index += kThreads)
                (*body)(index);
            lock.lock();
            if (++m_Done == kThreads)
                m_Finished.notify_one();
        }
    }

    std::mutex m_Mutex;
    std::condition_variable m_Wake;
    std::condition_variable m_Finished;
    const GameEngine::FunctionRef<void(uint32_t)>* m_Body = nullptr;
    uint32_t m_Count = 0;
    uint32_t m_Done = 0;
    uint64_t m_Generation = 0;
    bool m_Stop = false;
    std::thread m_Threads[kThreads];
};

// Two passes of `first` and `second` draws that may record on a worker, in one graphics submission. Returns the lists
// that they recorded into.
std::array<const CommandList*, 2> RecordTwoPasses(RGFrame& frame, uint32_t first, uint32_t second)
{
    std::array<const CommandList*, 2> lists{};
    const uint32_t draws[2] = {first, second};
    const RGTexture colors[2] = {frame.CreateTexture("Rule.Color0", ColorDesc()),
                                 frame.CreateTexture("Rule.Color1", ColorDesc())};
    for (size_t pass = 0; pass < lists.size(); ++pass)
    {
        frame.AddPass(pass == 0 ? "Rule.Pass0" : "Rule.Pass1", 0,
                      [&](RGPassBuilder& p)
                      {
                          p.AllowRecordOnWorker(draws[pass]);
                          p.AttachColor(0, colors[pass], {.Load = RGLoadOp::Clear});
                      },
                      [&list = lists[pass]](RGContext& ctx) { list = ctx.Cmd; });
        frame.MarkOutput(colors[pass]);
    }
    frame.Execute();
    return lists;
}
} // namespace

// The rule by draw count: a pass records on a worker from kMinWorkerPassDraws draws on. A smaller pass records inline,
// and so does the pass beside it when it is then the only one left: a worker gains nothing on a lone pass.
TEST(RGRecord, OnlyTwoOrMorePassesOfEnoughDrawsRecordOnWorkers)
{
    constexpr uint32_t kEnough = RGFrame::kMinWorkerPassDraws;
    RenderGraph::Test::RecordStubDevice device;
    FramePools pools(&device);
    RecordWorkers workers;
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetRecordParallel(workers.Fork());

    frame.BeginFrame(0);
    const auto enough = RecordTwoPasses(frame, kEnough, kEnough);
    EXPECT_EQ(frame.Stats().WorkerPasses, 2u);
    EXPECT_NE(enough[0], enough[1]) << "each pass on a worker has a list of its own";

    frame.BeginFrame(1);
    const auto oneSmall = RecordTwoPasses(frame, kEnough, kEnough - 1u);
    EXPECT_EQ(frame.Stats().WorkerPasses, 0u) << "the small pass and the lone pass beside it";
    EXPECT_EQ(oneSmall[0], oneSmall[1]) << "both passes record into the submission's inline list";
    EXPECT_EQ(workers.Forks.load(), 1u) << "a submission with no worker pass forks nothing";
}

// A frame with pipeline statistics on records every pass inline: the pass and scope queries
// share one record state on the frame thread.
TEST(RGRecord, AStatisticsFrameRecordsEveryPassInline)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RecordWorkers workers;
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetRecordParallel(workers.Fork());
    frame.SetProfilingEnabled(true);
    frame.SetPipelineStatisticsEnabled(true);

    WorkerFrameSeen seen;
    DeclareWorkerFrame(frame, 0, seen);
    frame.Execute();
    dev->WaitForIdle();

    EXPECT_EQ(workers.Forks.load(), 0u);
    EXPECT_EQ(frame.Stats().WorkerPasses, 0u);
    EXPECT_TRUE(AllPassesInOneList(seen));
}

// A device without RenderingDeviceCapabilities::supportsPassRecordingOnWorkers records every
// pass inline, also with record workers set.
TEST(RGRecord, ADeviceWithoutWorkerRecordingRecordsEveryPassInline)
{
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableDynamicRendering = true;
    desc.enableSwapchain = false;
    auto dev = std::make_unique<DeviceWithoutWorkerRecording>();
    if (!dev->Initialize(desc))
        GTEST_SKIP() << "no headless device available";
    FramePools pools(dev.get());
    RecordWorkers workers;
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetRecordParallel(workers.Fork());

    WorkerFrameSeen seen;
    DeclareWorkerFrame(frame, 0, seen);
    frame.Execute();
    dev->WaitForIdle();

    EXPECT_EQ(workers.Forks.load(), 0u);
    EXPECT_EQ(frame.Stats().WorkerPasses, 0u);
    EXPECT_TRUE(AllPassesInOneList(seen));
}

// A warm frame whose passes record on workers asks for no memory in Execute, on any thread: the
// worker lists, the inline lists after them, their layout records and the submitted list array
// are kept and reused. Counted over 100 frames, on record threads that have each recorded before
// (PinnedRecordThreads). The same frames recorded inline are the control: when they count requests,
// the driver shares the hooked operator new (MoltenVK does), the process-wide count cannot isolate
// the engine, and WarmFramesWithWorkerPassesAllocateNothingWithoutADriver holds the engine's zero.
TEST(RGRecord, WarmFramesWithWorkerPassesAllocateNothingInExecute)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    if (!dev->GetCapabilities().supportsPassRecordingOnWorkers)
        GTEST_SKIP() << "the device cannot record passes on workers (no dynamic rendering)";
    FramePools inlinePools(dev.get());
    FramePools workerPools(dev.get());
    PinnedRecordThreads workers;
    RGFrame inlineFrame(dev.get(), &inlinePools.Persistent, &inlinePools.Transient, &inlinePools.Ring);
    RGFrame workerFrame(dev.get(), &workerPools.Persistent, &workerPools.Transient, &workerPools.Ring);
    workerFrame.SetRecordParallel(workers.Fork());

    constexpr uint64_t kWarmFrames = 8;
    constexpr uint64_t kCountedFrames = 100;
    CountExecuteAllocations(*dev, inlineFrame, 0, kWarmFrames);
    CountExecuteAllocations(*dev, workerFrame, 0, kWarmFrames);
    const uint64_t inlineAllocations = CountExecuteAllocations(*dev, inlineFrame, kWarmFrames, kCountedFrames);
    const uint64_t forksBefore = workers.Forks.load();
    const uint64_t workerAllocations = CountExecuteAllocations(*dev, workerFrame, kWarmFrames, kCountedFrames);
    RecordProperty("inlineExecuteAllocs", static_cast<int>(inlineAllocations));
    RecordProperty("workerExecuteAllocs", static_cast<int>(workerAllocations));

    ASSERT_EQ(workers.Forks.load() - forksBefore, kCountedFrames) << "the counted frames did not record on workers";
    if (const std::string_view why = GameEngine::Rendering::Testing::ValidationLayerCountSkipReason(*dev); !why.empty())
        GTEST_SKIP() << why;
    if (inlineAllocations > 0)
        GTEST_SKIP() << "the driver asks for memory through the hooked operator new: the same frames inline "
                     << "counted " << inlineAllocations << " requests (with worker passes: " << workerAllocations
                     << "); WarmFramesWithWorkerPassesAllocateNothingWithoutADriver holds the engine's count";
    EXPECT_EQ(workerAllocations, 0u) << "Execute with worker passes over " << kCountedFrames
                                     << " warm frames; the same frames inline: 0";
}

// A warm frame whose passes record on workers asks for no memory in Execute, on any thread, in a
// process with no driver (RecordStubDevice): every request counted is the engine's. Each submission
// with worker passes calls the record hook once, so an owning callable made for that call shows here.
TEST(RGRecord, WarmFramesWithWorkerPassesAllocateNothingWithoutADriver)
{
    RenderGraph::Test::RecordStubDevice device;
    FramePools pools(&device);
    PinnedRecordThreads workers;
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetRecordParallel(workers.Fork());

    constexpr uint64_t kWarmFrames = 8;
    constexpr uint64_t kCountedFrames = 100;
    CountExecuteAllocations(device, frame, 0, kWarmFrames);
    const uint64_t forksBefore = workers.Forks.load();
    const uint64_t allocations = CountExecuteAllocations(device, frame, kWarmFrames, kCountedFrames);
    RecordProperty("executeAllocs", static_cast<int>(allocations));

    ASSERT_EQ(workers.Forks.load() - forksBefore, kCountedFrames) << "the counted frames did not record on workers";
    EXPECT_EQ(allocations, 0u) << "Execute with worker passes over " << kCountedFrames << " warm frames";
    const auto& stats = frame.Stats();
    EXPECT_EQ(stats.WorkerPasses, 2u); // Worker1 and Worker3 on the last frame only
    EXPECT_GT(stats.RecordAndSubmitMs, 0.0);
    EXPECT_GE(stats.RecordAndSubmitMs, stats.QueueSubmitMs + stats.BarrierEmitMs);
}

// Reading Worker1's output on a separate queue splits the graphics work after Worker1 and before Worker3.
TEST(RGRecord, WorkerPassCountIncludesBothGraphicsSubmissions)
{
    RenderGraph::Test::RecordStubDevice device;
    FramePools pools(&device);
    PinnedRecordThreads workers;
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetPhysicalQueueMap(RGFrame::kIdentityQueueMap);
    frame.SetRecordParallel(workers.Fork());
    RGFrameTestAccess::RecordEveryAllowedPassOnWorkers(frame); // each submission has one worker pass
    WorkerFrameSeen seen;
    const RGTexture first = DeclareWorkerFrame(frame, 0, seen);
    frame.AddComputePass("ReadWorker1", 0,
                         [&](RGPassBuilder& p)
                         {
                             p.RequestAsyncCompute();
                             p.Read(first);
                             p.PreventCulling();
                         },
                         [](RGContext&) {});
    frame.Execute();

    ASSERT_EQ(workers.Forks.load(), 2u);
    EXPECT_EQ(frame.Stats().WorkerPasses, 2u);
}

namespace
{
// Runs one DeclareWorkerFrame frame, then the pool's slot collection, and returns the timing rows
// of the frame before it (headless, every frame uses query slot 0).
std::vector<RGFrame::RGPassTiming> RunProfiledWorkerFrame(IDevice& dev, RGFrame& frame, uint64_t frameIndex,
                                                          uint32_t idlePass = kWorkerFramePasses)
{
    WorkerFrameSeen seen;
    DeclareWorkerFrame(frame, frameIndex, seen, idlePass);
    frame.Execute();
    dev.WaitForIdle();
    dev.GetQueryPool()->BeginFrame(dev.GetFrameIndex());
    return frame.LastFrameProfiling().Passes;
}
} // namespace

// The timing rows of passes that record on workers equal the rows of the same frame recorded
// inline: the same names and order, the same timestamp query indices, and resolved GPU spans. The
// frame thread takes the query indices in recording order before the workers write them.
TEST(RGRecord, WorkerPassTimingsUseTheQueryIndicesOfInlineRecording)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    if (!dev->GetCapabilities().supportsPassRecordingOnWorkers)
        GTEST_SKIP() << "the device cannot record passes on workers (no dynamic rendering)";
    IQueryPool* queries = dev->GetQueryPool();
    if (!queries || !queries->IsValid() || queries->GetTimestampPeriod() <= 0.0)
        GTEST_SKIP() << "no timestamp support on this device";
    queries->BeginFrame(dev->GetFrameIndex());
    FramePools pools(dev.get());
    RecordWorkers workers;
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);

    RunProfiledWorkerFrame(*dev, frame, 0); // inline
    frame.SetRecordParallel(workers.Fork());
    const std::vector<RGFrame::RGPassTiming> inlineRows = RunProfiledWorkerFrame(*dev, frame, 1);
    frame.SetRecordParallel({});
    const std::vector<RGFrame::RGPassTiming> workerRows = RunProfiledWorkerFrame(*dev, frame, 2);

    EXPECT_EQ(workers.Forks.load(), 1u) << "frame 1 recorded on workers";
    ASSERT_EQ(inlineRows.size(), kWorkerFramePasses);
    ASSERT_EQ(workerRows.size(), kWorkerFramePasses);
    EXPECT_EQ(frame.LastResolveStats().ReadFailures, 0u);
    EXPECT_EQ(frame.LastResolveStats().InvalidQueryIndices, 0u);
    for (uint32_t row = 0; row < kWorkerFramePasses; ++row)
    {
        EXPECT_STREQ(workerRows[row].Name, inlineRows[row].Name) << "row " << row;
        EXPECT_EQ(workerRows[row].PassId, inlineRows[row].PassId) << "row " << row;
        EXPECT_EQ(workerRows[row].BeginQuery, inlineRows[row].BeginQuery) << "row " << row;
        EXPECT_EQ(workerRows[row].EndQuery, inlineRows[row].EndQuery) << "row " << row;
        EXPECT_NE(workerRows[row].BeginQuery, ~0u) << "row " << row;
        EXPECT_GE(workerRows[row].GpuSpanMs, 0.0) << "row " << row;
        EXPECT_GT(workerRows[row].CpuMs, 0.0) << "row " << row;
    }
}

// An idle pass has no timing row. With Worker1 idle, Worker3 still records on a worker, and the rows of the
// three other passes equal the rows of the same frame recorded inline: names, order and query indices.
TEST(RGRecord, AnIdlePassBesideWorkerPassesHasNoTimingRowAndKeepsTheOtherRows)
{
    auto dev = MakeDevice(false);
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    if (!dev->GetCapabilities().supportsPassRecordingOnWorkers)
        GTEST_SKIP() << "the device cannot record passes on workers (no dynamic rendering)";
    IQueryPool* queries = dev->GetQueryPool();
    if (!queries || !queries->IsValid() || queries->GetTimestampPeriod() <= 0.0)
        GTEST_SKIP() << "no timestamp support on this device";
    queries->BeginFrame(dev->GetFrameIndex());
    FramePools pools(dev.get());
    RecordWorkers workers;
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.SetProfilingEnabled(true);
    RGFrameTestAccess::RecordEveryAllowedPassOnWorkers(frame); // Worker3 is the one worker pass that is not idle
    constexpr uint32_t kIdleWorker = 1;

    RunProfiledWorkerFrame(*dev, frame, 0, kIdleWorker); // inline
    frame.SetRecordParallel(workers.Fork());
    const std::vector<RGFrame::RGPassTiming> inlineRows = RunProfiledWorkerFrame(*dev, frame, 1, kIdleWorker);
    EXPECT_EQ(frame.Stats().IdlePasses, 1u);
    EXPECT_EQ(frame.Stats().WorkerPasses, 1u) << "Worker3 alone records on a worker";
    frame.SetRecordParallel({});
    const std::vector<RGFrame::RGPassTiming> workerRows = RunProfiledWorkerFrame(*dev, frame, 2, kIdleWorker);

    EXPECT_EQ(workers.Forks.load(), 1u) << "frame 1 recorded Worker3 on a worker";
    ASSERT_EQ(inlineRows.size(), kWorkerFramePasses - 1u) << "the idle pass has a row";
    ASSERT_EQ(workerRows.size(), kWorkerFramePasses - 1u) << "the idle pass has a row";
    EXPECT_STREQ(workerRows[0].Name, "Workers.Inline0");
    EXPECT_STREQ(workerRows[1].Name, "Workers.Inline2");
    EXPECT_STREQ(workerRows[2].Name, "Workers.Worker3");
    EXPECT_EQ(frame.LastResolveStats().ReadFailures, 0u);
    EXPECT_EQ(frame.LastResolveStats().InvalidQueryIndices, 0u);
    for (uint32_t row = 0; row < kWorkerFramePasses - 1u; ++row)
    {
        EXPECT_STREQ(workerRows[row].Name, inlineRows[row].Name) << "row " << row;
        EXPECT_EQ(workerRows[row].BeginQuery, inlineRows[row].BeginQuery) << "row " << row;
        EXPECT_EQ(workerRows[row].EndQuery, inlineRows[row].EndQuery) << "row " << row;
        EXPECT_NE(workerRows[row].BeginQuery, ~0u) << "row " << row;
    }
}

// The recorder hands the command list StoreOp::None for a read-only depth attach,
// and VK_ATTACHMENT_STORE_OP_NONE preserves an attachment's
// contents only for as long as nothing writes it during the render pass. What
// suppresses the writes is vkCmdSetDepthWriteEnable(VK_FALSE), which SetPipeline
// issues only inside a dynamic render pass. A
// LEGACY render pass leaves every pipeline's compiled depthWriteEnable in force,
// so NONE there would leave the depth contents undefined — and the device
// version alone does not rule that combination out: the minimal-fallback path in
// VulkanDevice::CreateLogicalDevice clears dynamic-rendering support without
// lowering the reported apiVersion. Degrade to STORE, which preserves the
// contents; DONT_CARE would discard depth a later pass still samples.
TEST(RGRecord, StoreOpNoneDegradesToStoreWhenWritesAreNotSuppressed)
{
    using SO = RenderPassDesc::StoreOp;

    EXPECT_EQ(VulkanCommandList::ResolveStoreOp(SO::None, /*storeOpNoneUsable=*/true),
              VK_ATTACHMENT_STORE_OP_NONE);
    EXPECT_EQ(VulkanCommandList::ResolveStoreOp(SO::None, /*storeOpNoneUsable=*/false),
              VK_ATTACHMENT_STORE_OP_STORE)
        << "NONE without the write suppression must fall back to STORE, not DONT_CARE";

    // The caller's own choice is passed through on both paths.
    EXPECT_EQ(VulkanCommandList::ResolveStoreOp(SO::Store, true), VK_ATTACHMENT_STORE_OP_STORE);
    EXPECT_EQ(VulkanCommandList::ResolveStoreOp(SO::Store, false), VK_ATTACHMENT_STORE_OP_STORE);
    EXPECT_EQ(VulkanCommandList::ResolveStoreOp(SO::DontCare, true),
              VK_ATTACHMENT_STORE_OP_DONT_CARE);
    EXPECT_EQ(VulkanCommandList::ResolveStoreOp(SO::DontCare, false),
              VK_ATTACHMENT_STORE_OP_DONT_CARE);
}

// A declared copy of source layer 1 into destination layer 0: destination layer 0 takes the depth of source
// layer 1, and destination layer 1 keeps its clear. Two different indices show which one is the source.
TEST(RGRecord, CopyTextureLayerCopiesOneDepthLayer)
{
    DisarmValidationAssert();
    auto dev = MakeDevice(/*debugLayer=*/true);
    if (!dev)
        GTEST_SKIP() << "no device available";
    const bool validationActive = dev->GetValidationStats().Enabled;
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    dev->ResetValidationStats();

    constexpr uint32_t kSize = 8;
    constexpr uint32_t kLayers = 2;
    constexpr uint32_t kSrcLayer = 1;
    constexpr uint32_t kDstLayer = 0;
    constexpr uint32_t kTexels = kSize * kSize;
    constexpr size_t kLayerBytes = static_cast<size_t>(kTexels) * sizeof(float);
    constexpr float kSrcDepth[kLayers] = {0.25f, 0.75f};
    constexpr float kDstDepth = 0.5f;
    const char* const kFillSrc[kLayers] = {"CopyLayer.FillSrc0", "CopyLayer.FillSrc1"};
    const char* const kFillDst[kLayers] = {"CopyLayer.FillDst0", "CopyLayer.FillDst1"};
    const char* const kReadback[kLayers] = {"CopyLayer.Readback0", "CopyLayer.Readback1"};
    const BufferHandle readback = dev->CreateReadbackBuffer(kLayerBytes * kLayers, "CopyLayer.Readback");
    ASSERT_TRUE(readback.IsValid());

    frame.BeginFrame(0);
    TextureDesc desc = DepthDesc(kSize, kSize);
    desc.arrayLayers = kLayers;
    desc.usage |= static_cast<uint32_t>(TextureUsage::TransferSrc | TextureUsage::TransferDst);
    const RGTexture src = frame.CreateTexture("CopyLayer.Src", desc);
    const RGTexture dst = frame.CreateTexture("CopyLayer.Dst", desc);
    for (uint32_t layer = 0; layer < kLayers; ++layer)
    {
        const RGRange range{.BaseLayer = layer, .LayerCount = 1};
        frame.AddPass(kFillSrc[layer], 0,
                      [&, layer, range](RGPassBuilder& p)
                      {
                          p.AttachDepth(src, {.Load = RGLoadOp::Clear, .Clear = {.Depth = kSrcDepth[layer]}},
                                        RGDepthAccess::ReadWrite, range);
                      },
                      [](RGContext&) {});
        frame.AddPass(kFillDst[layer], 0,
                      [&, range](RGPassBuilder& p)
                      {
                          p.AttachDepth(dst, {.Load = RGLoadOp::Clear, .Clear = {.Depth = kDstDepth}},
                                        RGDepthAccess::ReadWrite, range);
                      },
                      [](RGContext&) {});
    }
    frame.AddPass("CopyLayer.Copy", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.Read(src, RGTextureRead::CopySrc, RGRange{.BaseLayer = kSrcLayer, .LayerCount = 1});
                      p.Write(dst, RGTextureWrite::CopyDst, RGRange{.BaseLayer = kDstLayer, .LayerCount = 1});
                  },
                  [src, dst](RGContext& ctx)
                  { ctx.Cmd->CopyTextureLayer(ctx.GetTexture(src), kSrcLayer, ctx.GetTexture(dst), kDstLayer); });
    for (uint32_t layer = 0; layer < kLayers; ++layer)
        frame.AddPass(kReadback[layer], 0,
                      [&, layer](RGPassBuilder& p)
                      {
                          p.Read(dst, RGTextureRead::CopySrc, RGRange{.BaseLayer = layer, .LayerCount = 1});
                          p.PreventCulling();
                      },
                      [dst, readback, layer](RGContext& ctx)
                      {
                          ctx.Cmd->CopyTextureSubresourceToBuffer(ctx.GetTexture(dst), 0, layer, readback, kSize, kSize,
                                                                  0, 0, layer * kLayerBytes);
                      });
    frame.Execute();
    dev->WaitForIdle();

    const auto* texels = static_cast<const float*>(dev->MapBuffer(readback));
    ASSERT_NE(texels, nullptr);
    const float expected[kLayers] = {kSrcDepth[kSrcLayer], kDstDepth};
    uint32_t matching[kLayers] = {};
    float first[kLayers] = {};
    for (uint32_t layer = 0; layer < kLayers; ++layer)
    {
        first[layer] = texels[layer * kTexels];
        for (uint32_t i = 0; i < kTexels; ++i)
            matching[layer] += texels[layer * kTexels + i] == expected[layer] ? 1u : 0u;
    }
    dev->UnmapBuffer(readback);
    dev->DestroyBuffer(readback);
    EXPECT_EQ(matching[0], kTexels) << "destination layer 0 takes the depth of source layer 1; first texel "
                                    << first[0];
    EXPECT_EQ(matching[1], kTexels) << "destination layer 1 keeps its clear; first texel " << first[1];
    if (validationActive)
    {
        const ValidationStats stats = dev->GetValidationStats();
        EXPECT_EQ(stats.ErrorCount, 0u) << VuidSummary(stats);
    }
}
