// M1 steady-state allocation test: after two warm-up frames, building +
// compiling an identical frame must perform only a small bounded number of heap
// allocations (member scratch retains capacity; the arena retains its blocks).
// This pins the immediate-mode design's core perf claim — and fails loudly if
// someone reintroduces per-frame vector churn.
//
// Counted by the allocation counter in a process-wide window around the
// steady-state frame.

#include "AllocationCountSkip.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGGraph.h"
#include "Tests/RenderGraph/RGTestDevice.h"

#include <gtest/gtest.h>

#include "Memory/AllocationCountScope.h"

#include <cstdio>

using namespace GameEngine::Rendering::RenderGraph;
using GameEngine::Rendering::RenderGraph::Test::FramePools;

namespace
{
// Pool names as long as the pipeline's ("Pipeline.<p>.View<id>.<name>"): longer than a short
// string holds inline, so a lookup that builds a std::string asks for memory.
constexpr const char* kHistoryName = "Pipeline.AllocTest.View7.History";
constexpr const char* kCountersName = "Pipeline.AllocTest.View7.Counters";

// Where a frame's two resources come from: the persistent pool by name, or the transient pool.
enum class FrameResources
{
    Pooled,
    Transient,
};

// One frame: a pass draws into the history and writes the counters, and a second pass copies
// from the history. With pooled resources the write-back sets the state and the transfer usage.
void DeclareFrame(RGFrame& frame, FrameResources resources)
{
    using namespace GameEngine::Rendering;
    TextureDesc history;
    history.width = 64;
    history.height = 64;
    history.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    history.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget);
    BufferDesc counters;
    counters.size = 256;
    counters.usage = static_cast<uint32_t>(BufferUsage::Storage);
    counters.memoryUsage = BufferMemoryUsage::DeviceLocal;

    const bool pooled = resources == FrameResources::Pooled;
    const RGTexture hist = pooled ? frame.ImportPersistentTexture(kHistoryName, history)
                                  : frame.CreateTexture(kHistoryName, history);
    const RGBuffer count = pooled ? frame.ImportPersistentBuffer(kCountersName, counters)
                                  : frame.CreateBuffer(kCountersName, counters);
    // No pass reads the transient outputs, so both passes keep themselves from the cull.
    frame.AddPass(
        "DrawHistory", 0,
        [hist, count](RGPassBuilder& p)
        {
            p.AttachColor(0, hist);
            p.Write(count);
            p.PreventCulling();
        },
        [](RGContext&) {});
    frame.AddPass(
        "CopyHistory", 0,
        [hist, count](RGPassBuilder& p)
        {
            p.Read(hist, RGTextureRead::CopySrc);
            p.Write(count, RGBufferWrite::CopyDst);
            p.PreventCulling();
        },
        [](RGContext&) {});
}

// A representative editor-shaped frame: depth prepass, 4 CSM cascade layers,
// compute cull that asks for the compute queue, a compute pass that does not ask, world, a 3-pass post chain,
// an imported history, and an independent preview chain (second component). Queue placement runs as in a frame.
void BuildRepresentativeFrame(RGGraph& g)
{
    g.BeginFrame();

    RGResourceDesc texDesc;
    texDesc.Kind = RGResourceKind::Texture;
    auto tex = [&](const char* name, uint32_t mips = 1, uint32_t layers = 1)
    {
        RGResourceDesc d = texDesc;
        d.Name = name;
        d.MipLevels = mips;
        d.ArrayLayers = layers;
        return g.CreateResource(d);
    };
    auto buf = [&](const char* name)
    {
        RGResourceDesc d;
        d.Kind = RGResourceKind::Buffer;
        d.SizeBytes = 4096;
        d.Name = name;
        return g.CreateResource(d);
    };

    RGResourceId depth = tex("Depth");
    RGResourceId shadow = tex("ShadowArray", 1, 4);
    RGResourceId lights = buf("LightLists");
    RGResourceId color = tex("SceneColor");
    RGResourceId bloomA = tex("BloomA");
    RGResourceId bloomB = tex("BloomB");
    RGResourceId ldr = tex("LDR");
    // History is a rotating PAIR (read frame N-1, write frame N) — sampling
    // the texture a pass also attaches is the feedback-loop shape the barrier
    // combiner asserts against.
    RGResourceId histPrev = tex("HistoryPrev");
    RGResourceId hist = tex("History");
    RGResourceId pvColor = tex("PreviewColor");
    RGResourceId pvOut = tex("PreviewOut");
    g.MarkImported(histPrev, RGImageLayout::ShaderReadOnly);
    g.MarkImported(hist, RGImageLayout::ShaderReadOnly);
    g.MarkExternal(ldr);
    g.MarkExternal(pvOut);

    RGPassId pre = g.AddPass({"DepthPrepass"});
    g.Write(pre, depth, RGAccess::DepthWrite);
    for (uint32_t i = 0; i < 4; ++i)
    {
        RGPassId cascade = g.AddPass({"Cascade"});
        g.Write(cascade, shadow, RGAccess::DepthWrite, RGRange{0, kRemaining, i, 1});
    }
    RGPassId cull = g.AddPass({"ClusterCull", 0, RGQueue::Compute});
    g.Read(cull, depth, RGAccess::Sampled);
    g.Write(cull, lights, RGAccess::StorageWrite);
    RGResourceId exposure = buf("Exposure");
    RGPassId snapshot = g.AddPass({"ExposureSnapshot", 0, RGQueue::Compute});
    g.Write(snapshot, exposure, RGAccess::StorageWrite);
    g.RequestAsyncCompute(cull);
    RGPassId world = g.AddPass({"World"});
    g.Read(world, exposure, RGAccess::StorageRead);
    g.Read(world, depth, RGAccess::DepthRead);
    g.Read(world, shadow, RGAccess::Sampled);
    g.Read(world, lights, RGAccess::StorageRead);
    g.Read(world, histPrev, RGAccess::Sampled);
    g.Write(world, color, RGAccess::ColorAttachment);
    g.Write(world, hist, RGAccess::ColorAttachment); // history update (rotated pair)
    RGPassId blurH = g.AddPass({"BloomH"});
    g.Read(blurH, color, RGAccess::Sampled);
    g.Write(blurH, bloomA, RGAccess::ColorAttachment);
    RGPassId blurV = g.AddPass({"BloomV"});
    g.Read(blurV, bloomA, RGAccess::Sampled);
    g.Write(blurV, bloomB, RGAccess::ColorAttachment);
    RGPassId tonemap = g.AddPass({"Tonemap"});
    g.Read(tonemap, color, RGAccess::Sampled);
    g.Read(tonemap, bloomB, RGAccess::Sampled);
    g.Write(tonemap, ldr, RGAccess::ColorAttachment);
    RGPassId pvWorld = g.AddPass({"PreviewWorld"});
    g.Write(pvWorld, pvColor, RGAccess::ColorAttachment);
    RGPassId pvEncode = g.AddPass({"PreviewEncode"});
    g.Read(pvEncode, pvColor, RGAccess::Sampled);
    g.Write(pvEncode, pvOut, RGAccess::ColorAttachment);

    g.Compile();
    g.Schedule();
    g.PlaceQueues(RGGraph::kIdentityQueueMap);
    g.GenerateBarriers(RGGraph::kIdentityQueueMap);
    g.BuildSubmissionPlan();
}
} // namespace

TEST(RGAlloc, SteadyStateFrameHeapAllocationsAreBounded)
{
    RGGraph g;
    BuildRepresentativeFrame(g); // frame 0: capacities grow
    BuildRepresentativeFrame(g); // frame 1: settle

    uint64_t allocs = 0;
    {
        const GameEngine::Memory::AllocationCountScope frame(GameEngine::Memory::CountWindow::Process);
        BuildRepresentativeFrame(g); // frame 2: steady state
        allocs = frame.Count();
    }
    std::printf("[RenderGraph] steady-state frame heap allocations: %llu\n",
                static_cast<unsigned long long>(allocs));
    RecordProperty("steadyStateAllocs", static_cast<int>(allocs));
    // ZERO. After the flat-CSR conversion (barrier combos/needy-masks/mip-runs,
    // cluster keys/in-degrees, bounded submission Waits) every byte of frame
    // scratch is a capacity-retained member or arena block — a steady-state
    // frame performs no heap allocation at all (pre-hygiene baseline: ~376).
    // If this fails, something reintroduced per-frame churn (the old design's
    // failure mode); fix it with member scratch, don't raise the bound.
    EXPECT_EQ(allocs, 0u) << "per-frame heap churn crept back into the RenderGraph hot path";
}

// Allocation counts of one warm frame: begin and declaration, then Execute.
struct WarmFrameCounts
{
    uint64_t Declared = 0;
    uint64_t Executed = 0;
    uint32_t RenderPassesBegun = 0;
};

WarmFrameCounts CountWarmFrame(RGFrame& frame, uint64_t frameIndex, FrameResources resources)
{
    WarmFrameCounts counts;
    const GameEngine::Memory::AllocationCountScope window(GameEngine::Memory::CountWindow::Process);
    frame.BeginFrame(frameIndex);
    DeclareFrame(frame, resources);
    counts.Declared = window.Count();
    frame.Execute();
    counts.Executed = window.Count() - counts.Declared;
    counts.RenderPassesBegun = frame.Stats().RenderPassesBegun;
    return counts;
}

// A warm frame finds its pooled resources by name and writes their state back without a heap
// allocation: its begin, imports and passes ask for no memory, and its Execute asks for no more
// than the same passes over transient resources. The device's own requests are recorded only.
TEST(RGAlloc, AWarmFrameFindsAndWritesBackPooledResourcesWithoutAllocating)
{
    auto dev = GameEngine::Rendering::RenderGraph::Test::MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    FramePools pooledPools(dev.get());
    FramePools transientPools(dev.get());
    RGFrame pooledFrame(dev.get(), &pooledPools.Persistent, &pooledPools.Transient, &pooledPools.Ring);
    RGFrame transientFrame(dev.get(), &transientPools.Persistent, &transientPools.Transient,
                           &transientPools.Ring);
    // Warm-up: the first frame creates, the second widens the history for its copy, and the
    // rest retire the replaced physical and settle every capacity.
    uint64_t frameIndex = 0;
    for (; frameIndex < 8; ++frameIndex)
    {
        pooledFrame.BeginFrame(frameIndex);
        DeclareFrame(pooledFrame, FrameResources::Pooled);
        pooledFrame.Execute();
        transientFrame.BeginFrame(frameIndex);
        DeclareFrame(transientFrame, FrameResources::Transient);
        transientFrame.Execute();
    }
    dev->WaitForIdle();

    const WarmFrameCounts pooled = CountWarmFrame(pooledFrame, frameIndex, FrameResources::Pooled);
    dev->WaitForIdle();
    const WarmFrameCounts transient = CountWarmFrame(transientFrame, frameIndex, FrameResources::Transient);
    dev->WaitForIdle();
    RecordProperty("pooledExecuteAllocs", static_cast<int>(pooled.Executed));
    RecordProperty("transientExecuteAllocs", static_cast<int>(transient.Executed));

    ASSERT_GT(pooled.RenderPassesBegun, 0u) << "the draw pass of the pooled frame did not run";
    ASSERT_EQ(pooled.RenderPassesBegun, transient.RenderPassesBegun) << "the two frames ran different passes";
    if (const std::string_view why = GameEngine::Rendering::Testing::ValidationLayerCountSkipReason(*dev); !why.empty())
        GTEST_SKIP() << why;
    EXPECT_EQ(pooled.Declared, 0u) << "begin, imports and passes of a warm frame";
    EXPECT_EQ(pooled.Executed, transient.Executed)
        << "Execute over pooled resources (" << pooled.Executed << ") against the same passes over transient "
        << "resources (" << transient.Executed << "); transient declaration " << transient.Declared;
}
