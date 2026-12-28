// Slice 2.7: the GPU-driven core on RGFrame, over the REAL headless device
// with REAL shaders (rendering_test_shader_paths). T1 pins that the RenderGraph arm
// drops no culling submission. The offsets of AllocUpload are covered by
// RGUploadRingTests and not repeated here.

#include "AllocationCountSkip.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/HzbCullingStrategy.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "CascadeCommandCounts.h"
#include "RGPassQuery.h"
#include "Tests/RenderGraph/RGTestDevice.h"
#include "Tests/ScopedEnvVar.h"
#include "Tests/TestUtils.h"
#if defined(RENDERING_HAS_VULKAN)
#include "Vulkan/VulkanDevice/VulkanDevice.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::RenderGraph;
using GameEngine::Rendering::RenderGraph::Test::MakeHeadlessDevice;
namespace RGQuery = GameEngine::Testing::RGQuery;

namespace
{
std::vector<uint8_t> TestShaderLoader(const char* name)
{
    if (!name || !name[0])
        return {};
    return Utils::ReadFile(Tests::TestShaderPathResolver(name).string());
}

constexpr const char* kScatterPackage = "Shaders/draw_command_scatter.shaderpkg";
constexpr const char* kScatterStatsPackage = "Shaders/draw_command_scatter_stats.shaderpkg";
constexpr const char* kRowSumsPackage = "Shaders/draw_stream_row_sums.shaderpkg";
constexpr const char* kGroupCompactPackage = "Shaders/draw_stream_group_compact.shaderpkg";
constexpr const char* kScatterPipelineNotCreated =
    "the device did not create the scatter pipeline from its loaded package (the [GPUDrawStream] log line has the reason)";
constexpr const char* kGroupCompactPipelineNotCreated =
    "the device did not create the group-compact pipeline from its loaded package (the [GPUDrawStream] log line has the reason)";
constexpr const char* kHarnessNotInitialized =
    "the scene, the builder or the scatter pipeline did not initialize on this device";

// Uses the load that the production code performs. The suite's build writes every
// stock package, so a package that does not load is a failure that names it.
::testing::AssertionResult PackagesLoad(std::initializer_list<const char*> packages)
{
    for (const char* package : packages)
    {
        std::string error;
        if (LoadComputeStageBytes(package, ShaderSourceKind::SpirV, &TestShaderLoader, &error).empty())
            return ::testing::AssertionFailure() << package << " does not load: " << error;
    }
    return ::testing::AssertionSuccess();
}

// The builder falls back to one of the two scatter packages for every fetch variant, and every scatter call runs
// the row sums, so with them loaded a scatter pipeline that is not valid has a device cause.
::testing::AssertionResult ScatterPackagesLoad()
{
    return PackagesLoad({kScatterPackage, kScatterStatsPackage, kRowSumsPackage});
}

struct FramePools
{
    RGResourcePool Persistent;
    RGTransientPool Transient;
    RGUploadRing Ring;
    explicit FramePools(IDevice* d) : Persistent(d), Transient(d), Ring(d, 2, 64 * 1024) {}
};

ViewCullingInput MakeView(uint32_t viewId, uint32_t instanceCount)
{
    ViewCullingInput v{};
    v.viewId = viewId;
    v.cascadeIndex = kCullingCascadeIndexNone;
    v.instanceCount = instanceCount;
    v.firstInstance = 0;
    v.nearPlane = 0.1f;
    v.farPlane = 100.0f;
    return v;
}

// First SCHEDULED index of the query, or -1. Query is Exact/Subtree/Family —
// never a substring: test-authored names here ("Skinning", "World") are full
// names, and production ones ("GPUCulling.View9.C252") collide by extension.
template <class Query>
int PosOf(const RGGraph& g, const Query& q)
{
    const auto idx = RGQuery::ScheduledIndex(g, q);
    return idx.has_value() ? static_cast<int>(*idx) : -1;
}
} // namespace

#define RG_REQUIRE_DEVICE(dev)                                                                        \
    auto dev = MakeHeadlessDevice();                                                                   \
    if (!dev)                                                                                          \
    GTEST_SKIP() << "no headless device available"

// T1 — THE critical pin: BeginFrame(RGFrame*) + SubmitView/SubmitCascadeGroup
// + EndFrame must actually schedule culling passes and publish a valid
// frame-local visibility value (the guards used to drop every submission).
TEST(RGGpuDriven, CullingSubmissionsScheduleUnderTheRGArm)
{
    RG_REQUIRE_DEVICE(dev);
    ASSERT_TRUE(PackagesLoad({"Shaders/frustum_culling.shaderpkg"}));
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_NE(scene, nullptr);
    auto pipeline = GPUCullingFactory::CreateBalanced(dev.get());
    ASSERT_NE(pipeline, nullptr);

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    pipeline->BeginFrame(&frame, scene.get());
    pipeline->SubmitView(MakeView(/*viewId=*/7, /*instances=*/8));
    CascadeCullingGroup group{};
    group.viewId = 7;
    group.cascadeCount = 2;
    group.instanceCount = 8;
    pipeline->SubmitCascadeGroup(group);
    pipeline->EndFrame();

    ASSERT_TRUE(pipeline->GetVisibilityRG().IsValid())
        << "submissions were dropped — the RenderGraph arm is a no-op again";

    // Anchor a consumer so the chain survives cull, then execute for real.
    // EARLIER phase than the culling passes (kEarlySetup=0): at equal phase
    // insertion order alone would produce the expected order and the
    // culling-before-consumer assert below would be vacuous — only the RAW
    // edge can hold the consumer back.
    BufferDesc bd;
    bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    RGBuffer out = frame.CreateBuffer("Out", bd);
    frame.AddComputePass("Consumer", -100,
                         [&](RGPassBuilder& p)
                         {
                             p.Read(pipeline->GetVisibilityRG());
                             p.Write(out);
                         },
                         [](RGContext&) {});
    frame.MarkOutput(out);
    frame.Execute();
    dev->WaitForIdle();

    const int cullPos = PosOf(frame.Graph(), RGQuery::Subtree{"GPUCulling.View7"});
    const int consumerPos = PosOf(frame.Graph(), RGQuery::Exact{"Consumer"});
    EXPECT_GE(cullPos, 0) << "per-view culling pass missing from the schedule";
    ASSERT_GE(consumerPos, 0);
    EXPECT_LT(cullPos, consumerPos) << "culling must precede its consumer (RAW edge)";
    // Per-view ranges published exactly like the old arm (1 view + 2 cascades).
    EXPECT_EQ(pipeline->GetViewVisibilityRanges().size(), 3u);
}

// T2 — the skinning-atlas coupling: two writers + one reader through THREE
// separate imports of one physical must collapse to one resource id, order
// writer→writer→reader, and give the reader a real RAW barrier.
TEST(RGGpuDriven, AtlasImportsCollapseAndOrderWriters)
{
    RG_REQUIRE_DEVICE(dev);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

    BufferDesc atlasDesc;
    atlasDesc.size = 4096;
    atlasDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle atlasPhys = dev->CreateBuffer(atlasDesc);
    ASSERT_TRUE(atlasPhys.IsValid());

    frame.BeginFrame(0);
    RGBuffer a1 = frame.ImportExternalBuffer("SkinPaletteAtlas", atlasPhys);
    RGBuffer a2 = frame.ImportExternalBuffer("SkinPaletteAtlas.Retarget", atlasPhys);
    RGBuffer a3 = frame.ImportExternalBuffer("SkinPaletteAtlas.WorldRead", atlasPhys);
    EXPECT_EQ(a1.Id, a2.Id);
    EXPECT_EQ(a1.Id, a3.Id);

    frame.AddPass("Skinning", 0, [&](RGPassBuilder& p) { p.Write(a1); }, [](RGContext&) {});
    frame.AddPass("Retarget", 0, [&](RGPassBuilder& p) { p.Write(a2); }, [](RGContext&) {});
    RGTexture color = frame.CreateTexture("C", [] {
        TextureDesc d;
        d.width = 8; d.height = 8;
        d.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
        d.usage = static_cast<uint32_t>(TextureUsage::RenderTarget);
        return d;
    }());
    frame.AddPass("World", 0,
                  [&](RGPassBuilder& p)
                  {
                      p.Read(a3); // the slice-3 contract read
                      p.AttachColor(0, color, {.Load = RGLoadOp::Clear});
                  },
                  [](RGContext&) {});
    frame.MarkOutput(color);
    frame.Execute();
    dev->WaitForIdle();

    const int skin = PosOf(frame.Graph(), RGQuery::Exact{"Skinning"});
    const int retarget = PosOf(frame.Graph(), RGQuery::Exact{"Retarget"});
    const int world = PosOf(frame.Graph(), RGQuery::Exact{"World"});
    ASSERT_GE(skin, 0);
    ASSERT_GE(retarget, 0);
    ASSERT_GE(world, 0);
    EXPECT_LT(skin, retarget) << "writer order = recording order (WAW)";
    EXPECT_LT(retarget, world);

    bool worldRaw = false;
    bool vsInScope = false;
    for (const RGBarrier& b : frame.Graph().Barriers())
        if (b.Resource == a1.Id && (b.SrcAccess & RGAccessMask::ShaderWrite) != 0 &&
            (b.DstAccess & RGAccessMask::ShaderRead) != 0)
        {
            worldRaw = true;
            if ((b.DstStage & RGStage::VertexShader) != 0)
                vsInScope = true;
        }
    EXPECT_TRUE(worldRaw) << "the world read must chain from the atlas writers (one hazard state)";
    EXPECT_TRUE(vsInScope)
        << "the atlas consumer is the VERTEX shader — FS-only visibility is the slice-2 C gap";

    dev->DestroyBuffer(atlasPhys);
}

// T4 (shape) — the stream-ready barrier the cutover must never lose: covers
// transfer zero-fill AND compute writes, visible to indirect + vertex reads.
TEST(RGGpuDriven, StreamReadyBarrierShapeSurvives)
{
    const ResourceBarrier b = GPUDrawStreamBuilder::CreateStreamReadyBarrier();
    EXPECT_TRUE(b.srcStageMask & static_cast<uint64_t>(PipelineStageMask::ComputeShader));
    EXPECT_TRUE(b.srcStageMask & static_cast<uint64_t>(PipelineStageMask::Transfer));
    EXPECT_TRUE(b.srcAccessMask & static_cast<uint64_t>(ResourceAccessMask::ShaderWrite));
    EXPECT_TRUE(b.srcAccessMask & static_cast<uint64_t>(ResourceAccessMask::TransferWrite));
    EXPECT_TRUE(b.dstStageMask & static_cast<uint64_t>(PipelineStageMask::DrawIndirect));
    EXPECT_TRUE(b.dstAccessMask & static_cast<uint64_t>(ResourceAccessMask::IndirectCommandRead));
}

// T6 — the D5 decision gate: ONE visibility buffer across frames is only safe
// if the re-import's first touch carries a cross-frame execution dependency.
TEST(RGGpuDriven, SingleVisibilityBufferGetsCrossFrameFirstTouchDependency)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto pipeline = GPUCullingFactory::CreateBalanced(dev.get());
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

    RGResourceId visId = kInvalidId;
    for (uint64_t n = 0; n < 2; ++n)
    {
        frame.BeginFrame(n);
        pipeline->BeginFrame(&frame, scene.get());
        pipeline->SubmitView(MakeView(1, 8));
        pipeline->EndFrame();
        visId = pipeline->GetVisibilityRG().Id;
        BufferDesc bd;
        bd.size = 256;
        bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
        RGBuffer out = frame.CreateBuffer("Out", bd);
        frame.AddComputePass("Consumer", 0,
                             [&](RGPassBuilder& p)
                             {
                                 p.Read(pipeline->GetVisibilityRG());
                                 p.Write(out);
                             },
                             [](RGContext&) {});
        frame.MarkOutput(out);
        frame.Execute();
        dev->WaitForIdle();
    }

    // Frame 1's first touch of the re-imported buffer must carry the
    // BottomOfPipe-sourced execution dependency (PendingImportSync) — without
    // it, frame N+1's culling write races frame N's in-flight reads and D5
    // (single buffer) would have to revert to per-slot buffers.
    bool sawImportSync = false;
    for (const RGBarrier& b : frame.Graph().Barriers())
        if (b.Resource == visId && (b.SrcStage & RGStage::BottomOfPipe) != 0)
            sawImportSync = true;
    EXPECT_TRUE(sawImportSync) << "D5 single-visibility-buffer is NOT safe — revert to per-slot";
}

// E3 — the R2.1 deferred-dispatch seam: reserveOcclusionSlice publishes a
// phase-B range WITHOUT a dispatch; ScheduleOcclusionCullPass dispatches
// into it mid-declaration and lands AFTER a phase-A visibility reader (the
// WAR edge the whole cull→raster→cull seam hangs on); repeat calls no-op.
TEST(RGGpuDriven, OcclusionSliceReservationDefersDispatchBehindVisibilityWAR)
{
    RG_REQUIRE_DEVICE(dev);
    ASSERT_TRUE(PackagesLoad({"Shaders/frustum_culling.shaderpkg",
                              "Shaders/hzb_culling.shaderpkg"}));
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUCullingPipeline::SetHzbCullingShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto pipeline = GPUCullingFactory::CreateBalanced(dev.get());
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    // A stand-in HZB pyramid for the phase-B (mode 2) dispatch to sample.
    TextureDesc htd{};
    htd.width = htd.height = htd.depth = 1u;
    htd.mipLevels = htd.arrayLayers = htd.sampleCount = 1u;
    htd.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    htd.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    htd.debugName = "Test.HZB";
    TextureHandle hzbTex = dev->CreateTexture(htd);
    const RGTexture hzb =
        frame.ImportExternalTexture("Test.HZB", hzbTex, ResourceState::Common,
                                    TextureFormat::R32_FLOAT, 1u, 1u);

    pipeline->BeginFrame(&frame, scene.get());
    ViewCullingInput v = MakeView(/*viewId=*/9, /*instances=*/8);
    v.reserveOcclusionSlice = true;
    pipeline->SubmitView(v);
    pipeline->EndFrame();
    ASSERT_TRUE(pipeline->GetVisibilityRG().IsValid());

    // Ranges: phase-A slice + the reserved phase-B slice, disjoint offsets.
    const auto& ranges = pipeline->GetViewVisibilityRanges();
    ASSERT_EQ(ranges.size(), 2u);
    EXPECT_EQ(ranges[0].slicePhase, 0u);
    EXPECT_EQ(ranges[1].slicePhase, 1u);
    EXPECT_EQ(ranges[1].viewId, 9u);
    EXPECT_GE(ranges[1].visibilityOffset, ranges[0].visibilityOffset + ranges[0].visibilityCount)
        << "the reserved slice must not alias the phase-A slice";

    // Give the reader a later phase than the phase-B write. Only the dependency can keep it first.
    BufferDesc bd;
    bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    RGBuffer out = frame.CreateBuffer("Out", bd);
    frame.AddComputePass("PhaseAReader", PassPhase::kPostProcess,
                         [&](RGPassBuilder& p)
                         {
                             p.Read(pipeline->GetVisibilityRG());
                             p.Write(out);
                         },
                         [](RGContext&) {});

    // The deferred phase-B (mode 2) dispatch — recorded AFTER the reader
    // declaration, and its visibility WRITE must not hoist past the reader's
    // READ (WAR).
    pipeline->ScheduleOcclusionCullPass(frame, scene.get(), 9, hzb, /*hzbMipCount=*/1u);
    // Repeat call: the reservation is consumed — no second dispatch.
    pipeline->ScheduleOcclusionCullPass(frame, scene.get(), 9, hzb, /*hzbMipCount=*/1u);

    frame.MarkOutput(out);
    frame.Execute();
    dev->WaitForIdle();

    // Phase A is now the mode-1 HZB dispatch (frustum ∧ prevVisible), named with
    // the phase-A code C252; phase B is the mode-2 dispatch, C253.
    const int phaseA = PosOf(frame.Graph(), RGQuery::Exact{"GPUCulling.View9.C252"});
    const int reader = PosOf(frame.Graph(), RGQuery::Exact{"PhaseAReader"});
    const int phaseB = PosOf(frame.Graph(), RGQuery::Exact{"GPUCulling.View9.C253"});
    ASSERT_GE(phaseA, 0) << "phase-A (mode 1) dispatch missing";
    ASSERT_GE(reader, 0);
    ASSERT_GE(phaseB, 0) << "deferred phase-B dispatch missing";
    EXPECT_LT(phaseA, reader);
    EXPECT_LT(reader, phaseB)
        << "the phase-B write must stay behind the phase-A visibility reader (WAR)";

    EXPECT_EQ(RGQuery::CountDeclared(frame.Graph(), RGQuery::Exact{"GPUCulling.View9.C253"}), 1u)
        << "repeat ScheduleOcclusionCullPass must no-op (consumed guard)";

    dev->DestroyTexture(hzbTex);
}

// E4 — the strategy seam end-to-end: HzbCullingStrategy reserves the
// phase-B slice for the view's own generation and NOT for cascade slices
// (cascades stay frustum-only in v1 — the main-view HZB doesn't apply to
// light frusta).
TEST(RGGpuDriven, HzbStrategyReservesPhaseBForOwnSliceOnly)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto pipeline = GPUCullingFactory::CreateBalanced(dev.get());
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    pipeline->BeginFrame(&frame, scene.get());
    HzbCullingStrategy strategy;
    ViewCullingContext ctx{};
    ctx.Id = 4;
    ctx.CascadeIndex = kCullingCascadeIndexNone;
    ctx.InstanceCount = 8;
    ctx.CullingPipeline = pipeline.get();
    ctx.Scene = scene.get();
    strategy.ScheduleCulling(ctx);
    // A per-view cascade slice through the same strategy must NOT reserve.
    ctx.CascadeIndex = 1;
    strategy.ScheduleCulling(ctx);
    pipeline->EndFrame();

    const auto& ranges = pipeline->GetViewVisibilityRanges();
    ASSERT_EQ(ranges.size(), 3u) << "own slice + cascade slice + ONE phase-B reservation";
    uint32_t phaseB = 0;
    for (const auto& r : ranges)
        if (r.slicePhase == 1u)
        {
            ++phaseB;
            EXPECT_EQ(r.cascadeIndex, kCullingCascadeIndexNone)
                << "only the view's own (non-cascade) generation reserves";
        }
    EXPECT_EQ(phaseB, 1u);

    frame.Execute();
    dev->WaitForIdle();
}

// Introspection purity: the debug server's get_render_stats reports the scatter
// pipeline's readiness, and reading it must not be what makes it ready. Before
// IntrospectScatter existed the handler called GetOrCreateScatterPipeline —
// which loads SPIR-V, creates a Vulkan pipeline and latches the compact/stats
// variant axes — so a stats poll on a cold builder reported (and caused) its own
// side effect, and IsScatterStatsActive could flip between two consecutive polls
// with the reader as the only cause. This fails if any introspection accessor
// ever regains a creating path.
TEST(RGGpuDriven, IntrospectScatterNeverCreatesThePipeline)
{
    RG_REQUIRE_DEVICE(dev);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());

    // Cold builder: the render path has not scheduled a scatter pass yet.
    const auto cold = builder->IntrospectScatter();
    EXPECT_FALSE(cold.PipelineReady) << "a freshly initialized builder has no scatter pipeline";

    // Poll it the way a stats reader does. Repeated reads must be identical,
    // and none of them may warm anything.
    for (int poll = 0; poll < 4; ++poll)
        EXPECT_EQ(builder->IntrospectScatter(), cold) << "read " << poll << " moved the state";

    // Only the render path's explicit create changes the answer.
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
    {
        builder->Shutdown();
        GTEST_SKIP() << kScatterPipelineNotCreated;
    }

    const auto warm = builder->IntrospectScatter();
    EXPECT_TRUE(warm.PipelineReady) << "the snapshot must report what the render path built";
    EXPECT_EQ(builder->IntrospectScatter(), warm) << "reads stay pure once warm too";
    builder->Shutdown();
}

// E2 — ScheduleUnifiedScatter(RGFrame&): publishes the ordering proxy,
// consumes the registered slices, publishes consumer ranges, and the pass's
// first-touch barrier carries Transfer in its dst scope — the declared
// CopyDst write union that puts the cursor zero-fills INSIDE the barrier
// scope (cross-frame WAR rides this pass's global execution dependency; the
// fill bytes themselves are exec-recorded and covered by
// StreamReadyBarrierShapeSurvives + gate 1).
TEST(RGGpuDriven, ScheduleUnifiedScatterPublishesOrderingWithTransferInDstScope)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    BufferDesc vd;
    vd.size = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());
    RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
    const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

    BatchRegistry registry;
    registry.OnInstanceAdded(/*materialIndex=*/0u, /*meshIndex=*/0u, /*mirrored=*/false);

    builder->BeginArenaFrame();
    GPUDrawStreamBuilder::SliceRegistration slice{};
    slice.viewId                 = 1u;
    slice.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
    slice.disableVisibilityCheck = true;
    builder->RegisterSlice(slice);

    // Color-only slice (cascadeIndex none) — no shadow table needed, so the
    // depth-class span is unused (empty); empty color-class span = merge off.
    RGBuffer ordering = builder->ScheduleUnifiedScatter(
        frame, "E2", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres, sceneRG.Meshes, registry,
        /*materialDepthClass=*/{}, /*materialColorClass=*/{}, /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{}, 8u,
        static_cast<uint32_t>(scene->GetMeshes().size()));
    ASSERT_TRUE(ordering.IsValid());
    EXPECT_EQ(builder->GetPendingSliceCount(), 0u) << "slices consumed by the schedule";
    const auto range = builder->FindBatchDrawRange(
        1u, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 0u,
        GPUDrawStreamBuilder::SlicePhase::A);
    EXPECT_TRUE(range.IsValid()) << "the schedule publishes a consumer range per slice x batch";
    EXPECT_EQ(range.even.maxDrawCount, 1u) << "range bound = the batch's snapshot capacity";

    // HZB two-generation seam: a SECOND schedule call in the same app frame
    // registering the SAME (view, cascade) under SlicePhase::B must publish
    // its own range at a DISJOINT arena offset — and must not disturb the
    // phase-A lookup (the R2.1 recovery-generation contract).
    GPUDrawStreamBuilder::SliceRegistration sliceB = slice;
    sliceB.phase = GPUDrawStreamBuilder::SlicePhase::B;
    builder->RegisterSlice(sliceB);
    RGBuffer orderingB = builder->ScheduleUnifiedScatter(
        frame, "E2.B", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres, sceneRG.Meshes, registry,
        /*materialDepthClass=*/{}, /*materialColorClass=*/{}, /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{}, 8u,
        static_cast<uint32_t>(scene->GetMeshes().size()));
    ASSERT_TRUE(orderingB.IsValid());
    const auto rangeB = builder->FindBatchDrawRange(
        1u, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 0u,
        GPUDrawStreamBuilder::SlicePhase::B);
    ASSERT_TRUE(rangeB.IsValid()) << "phase-B generation publishes its own range";
    EXPECT_NE(rangeB.even.cmdByteOffset, range.even.cmdByteOffset)
        << "phase generations claim disjoint arena record ranges";
    EXPECT_NE(rangeB.even.countByteOffset, range.even.countByteOffset);
    const auto rangeA2 = builder->FindBatchDrawRange(
        1u, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 0u,
        GPUDrawStreamBuilder::SlicePhase::A);
    EXPECT_EQ(rangeA2.even.cmdByteOffset, range.even.cmdByteOffset)
        << "phase-B registration must not disturb the phase-A range";

    frame.MarkOutput(ordering);
    frame.Execute();
    dev->WaitForIdle();

    EXPECT_GE(PosOf(frame.Graph(), RGQuery::Subtree{"GPUDrawStream.Scatter"}), 0);
    bool transferInDst = false;
    for (const RGBarrier& bar : frame.Graph().Barriers())
        if (bar.Resource == ordering.Id && (bar.DstStage & RGStage::Transfer) != 0 &&
            (bar.DstAccess & RGAccessMask::TransferWrite) != 0)
            transferInDst = true;
    EXPECT_TRUE(transferInDst)
        << "the exec OPENS with Transfer-stage slot fills — the declared CopyDst write "
           "must put Transfer in the pass's barrier dst scope";

    dev->DestroyBuffer(visPhys);
}

namespace
{
// The counts of the last of several warm frames of one builder.
struct WarmScatterCounts
{
    uint64_t scheduleAllocations   = 0; // ScheduleUnifiedScatter, on this thread
    uint64_t recordAllocations     = 0; // the frame's record pass, on every thread
    uint64_t deviceSetAllocations  = 0; // one transient scatter set and its batch write, on this thread
    size_t   ranges                = 0;
    size_t   rangeInsertsBeforeEnd = 0;
};

// Registers one color slice of view 1 for each of `cascades`, in that order, and schedules
// `registry` on each of `frameCount` frames.
WarmScatterCounts CountWarmScatter(IDevice& device, GPUScene& scene, BufferHandle visibility,
                                   const BatchRegistry& registry, std::span<const uint8_t> cascades,
                                   uint32_t frameCount)
{
    using GameEngine::Memory::AllocationCountScope;
    using GameEngine::Memory::CountWindow;
    GPUDrawStreamBuilder builder(&device);
    EXPECT_TRUE(builder.Initialize());
    FramePools pools(&device);
    const DescriptorSetDesc setDesc{GPUDrawStreamBuilder::MakeScatterDescriptorSetLayout(), "GPUDrawScatter_DS0", true};
    std::vector<DescriptorWrite> writes(setDesc.layout.bindings.size());
    for (uint32_t b = 0; b < writes.size(); ++b)
    {
        writes[b].Binding = b;
        writes[b].Type    = DescriptorType::StorageBuffer;
        writes[b].Buffer  = visibility;
    }
    WarmScatterCounts counts;
    for (uint32_t f = 0; f < frameCount; ++f)
    {
        RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(f);
        {
            const AllocationCountScope set(CountWindow::ThisThread);
            device.WriteDescriptorSet(device.CreateDescriptorSet(setDesc), writes);
            counts.deviceSetAllocations = set.Count();
        }
        const RGBuffer vis = frame.ImportExternalBuffer("Vis", visibility);
        const GPUScene::GPUSceneFrameRG sceneRG = scene.ImportFrameResources(frame);
        builder.BeginArenaFrame();
        for (const uint8_t cascade : cascades)
        {
            GPUDrawStreamBuilder::SliceRegistration slice{};
            slice.viewId                 = 1u;
            slice.cascadeIndex           = cascade;
            slice.disableVisibilityCheck = true;
            builder.RegisterSlice(slice);
        }
        const AllocationCountScope schedule(CountWindow::ThisThread);
        const RGBuffer ordering = builder.ScheduleUnifiedScatter(
            frame, "Warm", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres, sceneRG.Meshes,
            registry, /*materialDepthClass=*/{}, /*materialColorClass=*/{}, /*meshPoolOrdered=*/{},
            /*orderedToGroup=*/{}, 8u, static_cast<uint32_t>(scene.GetMeshes().size()));
        counts.scheduleAllocations   = schedule.Count();
        counts.ranges                = builder.GetRangeCount();
        counts.rangeInsertsBeforeEnd = builder.GetRangeInsertsBeforeEnd();
        frame.MarkOutput(ordering);
        const AllocationCountScope record(CountWindow::Process);
        frame.Execute();
        counts.recordAllocations = record.Count();
        device.WaitForIdle();
    }
    builder.Shutdown();
    return counts;
}

// False when the device does not create the scatter pipeline.
bool ScatterPipelineAvailable(IDevice& device)
{
    GPUDrawStreamBuilder probe(&device);
    EXPECT_TRUE(probe.Initialize());
    const bool ready = probe.GetOrCreateScatterPipeline().IsValid();
    probe.Shutdown();
    return ready;
}

// A 4 KiB storage buffer that stands in for the visibility buffer.
BufferHandle MakeVisibilityStandIn(IDevice& device)
{
    BufferDesc desc;
    desc.size  = 4096;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    return device.CreateBuffer(desc);
}

constexpr uint32_t kWarmFrameCount = 6u;
constexpr uint32_t kWarmMaterials  = 64u;
constexpr uint32_t kLateCountSentinel = 0xC0DEu; // a count no scatter of the small scene writes
} // namespace

// On a warm frame, a published consumer range takes no heap allocation: the range map
// and the published-slice set keep their storage from frame to frame.
TEST(RGGpuDriven, WarmScheduleAllocatesNothingPerPublishedRange)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!ScatterPipelineAvailable(*dev))
        GTEST_SKIP() << kScatterPipelineNotCreated;
    const BufferHandle visPhys = MakeVisibilityStandIn(*dev);
    ASSERT_TRUE(visPhys.IsValid());

    BatchRegistry oneBatch;
    oneBatch.OnInstanceAdded(/*materialIndex=*/0u, /*meshIndex=*/0u, /*mirrored=*/false);
    BatchRegistry manyBatches;
    for (uint32_t m = 0; m < kWarmMaterials; ++m)
        manyBatches.OnInstanceAdded(m, /*meshIndex=*/0u, /*mirrored=*/false);

    constexpr std::array<uint8_t, 1> kColorSlice{GPUDrawStreamBuilder::kCascadeIndexNone};
    const WarmScatterCounts one  = CountWarmScatter(*dev, *scene, visPhys, oneBatch, kColorSlice, kWarmFrameCount);
    const WarmScatterCounts many = CountWarmScatter(*dev, *scene, visPhys, manyBatches, kColorSlice, kWarmFrameCount);
    ASSERT_EQ(one.ranges, 1u);
    ASSERT_EQ(many.ranges, kWarmMaterials);
    RecordProperty("AllocationsOneRange", static_cast<int>(one.scheduleAllocations));
    RecordProperty("AllocationsManyRanges", static_cast<int>(many.scheduleAllocations));
    // A range map that frees its storage on each frame regrows it on each frame and asks for more than one range does.
    EXPECT_EQ(many.scheduleAllocations, one.scheduleAllocations)
        << "a warm schedule of " << kWarmMaterials << " ranges allocates " << many.scheduleAllocations
        << " times, one range " << one.scheduleAllocations << " times";

    dev->DestroyBuffer(visPhys);
}

// The engine registers a view's color slice before its shadow cascades, but the color slice's keys
// sort after theirs. The slices publish in key order, so no range insert moves the ranges after it.
TEST(RGGpuDriven, ScatterPublishesTheSlicesOfAViewInKeyOrder)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!ScatterPipelineAvailable(*dev))
        GTEST_SKIP() << kScatterPipelineNotCreated;
    const BufferHandle visPhys = MakeVisibilityStandIn(*dev);
    ASSERT_TRUE(visPhys.IsValid());

    BatchRegistry manyBatches;
    for (uint32_t m = 0; m < kWarmMaterials; ++m)
        manyBatches.OnInstanceAdded(m, /*meshIndex=*/0u, /*mirrored=*/false);
    constexpr std::array<uint8_t, 5> kEngineOrder{GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 1u, 2u, 3u};
    const WarmScatterCounts counts = CountWarmScatter(*dev, *scene, visPhys, manyBatches, kEngineOrder, 2u);
    ASSERT_EQ(counts.ranges, kWarmMaterials * kEngineOrder.size());
    EXPECT_EQ(counts.rangeInsertsBeforeEnd, 0u);

    dev->DestroyBuffer(visPhys);
}

// On a warm frame, the scatter record pass allocates per slice only what the device allocates
// for one transient set and one batch write. A per-binding update adds three vectors per binding.
TEST(RGGpuDriven, WarmScatterRecordAllocatesOnlyTheDeviceSetPerSlice)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!ScatterPipelineAvailable(*dev))
        GTEST_SKIP() << kScatterPipelineNotCreated;
    const BufferHandle visPhys = MakeVisibilityStandIn(*dev);
    ASSERT_TRUE(visPhys.IsValid());

    BatchRegistry oneBatch;
    oneBatch.OnInstanceAdded(/*materialIndex=*/0u, /*meshIndex=*/0u, /*mirrored=*/false);
    constexpr std::array<uint8_t, 1> kOneSlice{GPUDrawStreamBuilder::kCascadeIndexNone};
    constexpr std::array<uint8_t, 5> kFiveSlices{GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 1u, 2u, 3u};
    const WarmScatterCounts one  = CountWarmScatter(*dev, *scene, visPhys, oneBatch, kOneSlice, kWarmFrameCount);
    const WarmScatterCounts five = CountWarmScatter(*dev, *scene, visPhys, oneBatch, kFiveSlices, kWarmFrameCount);
    RecordProperty("RecordAllocationsOneSlice", static_cast<int>(one.recordAllocations));
    RecordProperty("RecordAllocationsFiveSlices", static_cast<int>(five.recordAllocations));
    RecordProperty("DeviceSetAllocations", static_cast<int>(five.deviceSetAllocations));
    dev->DestroyBuffer(visPhys);
    if (const std::string_view why = GameEngine::Rendering::Testing::ValidationLayerCountSkipReason(*dev); !why.empty())
        GTEST_SKIP() << why;
    const uint64_t extraSlices = kFiveSlices.size() - kOneSlice.size();
    EXPECT_LE(five.recordAllocations, one.recordAllocations + extraSlices * five.deviceSetAllocations)
        << "the record pass of five slices allocates " << five.recordAllocations << " times, of one slice "
        << one.recordAllocations << " times; one device set allocates " << five.deviceSetAllocations << " times";
}

namespace
{
// The draw consolidation spans of one MeshPoolGroupPlan refresh; empty spans give the per-mesh tables. With
// the groups, the cascade slices use the shadow table, and each frame reads the ranges of `group`.
struct WarmScatterGroups
{
    std::span<const uint32_t> meshPoolOrdered;
    std::span<const uint32_t> orderedToGroup;
    uint32_t group     = 0u;
    uint32_t materials = 0u; // materials 0..materials-1 whose ranges each frame reads
};

// Returns the requests of each frame's ScheduleUnifiedScatter on this thread, with slicesPerFrame[f] slices on
// frame f; the count covers only the schedule call: not BeginArenaFrame and not Execute. `rangeBounds` gets
// each frame's read ranges, slice by slice ({maxDrawCount, cmdByteOffset, countByteOffset}), then the range count.
std::vector<uint64_t> CountSchedulePerFrame(IDevice& device, GPUScene& scene, BufferHandle visibility,
                                            const BatchRegistry& registry, std::span<const uint32_t> slicesPerFrame,
                                            const WarmScatterGroups& groups = {},
                                            std::vector<std::vector<uint32_t>>* rangeBounds = nullptr)
{
    const bool grouped = !groups.meshPoolOrdered.empty();
    using GameEngine::Memory::AllocationCountScope;
    using GameEngine::Memory::CountWindow;
    GPUDrawStreamBuilder builder(&device);
    EXPECT_TRUE(builder.Initialize());
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    std::vector<uint64_t> counts;
    counts.reserve(slicesPerFrame.size());
    for (uint32_t f = 0; f < slicesPerFrame.size(); ++f)
    {
        frame.BeginFrame(f);
        const RGBuffer vis = frame.ImportExternalBuffer("Vis", visibility);
        const GPUScene::GPUSceneFrameRG sceneRG = scene.ImportFrameResources(frame);
        builder.BeginArenaFrame();
        for (uint32_t s = 0; s < slicesPerFrame[f]; ++s)
        {
            GPUDrawStreamBuilder::SliceRegistration slice{};
            slice.viewId                 = 1u;
            slice.cascadeIndex           = s == 0u ? GPUDrawStreamBuilder::kCascadeIndexNone : static_cast<uint8_t>(s - 1u);
            if (grouped && s > 0u)
                slice.table = GPUDrawStreamBuilder::SliceTable::Shadow;
            slice.disableVisibilityCheck = true;
            builder.RegisterSlice(slice);
        }
        RGBuffer ordering;
        {
            const AllocationCountScope schedule(CountWindow::ThisThread);
            ordering = builder.ScheduleUnifiedScatter(
                frame, "Warm", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres, sceneRG.Meshes,
                registry, /*materialDepthClass=*/{}, /*materialColorClass=*/{}, groups.meshPoolOrdered,
                groups.orderedToGroup, 8u, static_cast<uint32_t>(scene.GetMeshes().size()));
            counts.push_back(schedule.Count());
        }
        if (rangeBounds != nullptr)
        {
            std::vector<uint32_t>& bounds = rangeBounds->emplace_back();
            for (uint32_t s = 0; s < slicesPerFrame[f]; ++s)
                for (uint32_t m = 0; m < groups.materials; ++m)
                {
                    const auto even = builder
                                          .FindBatchDrawRange(1u,
                                                              s == 0u ? GPUDrawStreamBuilder::kCascadeIndexNone
                                                                      : static_cast<uint8_t>(s - 1u),
                                                              m, groups.group, GPUDrawStreamBuilder::SlicePhase::A)
                                          .even;
                    bounds.insert(bounds.end(), {even.maxDrawCount, static_cast<uint32_t>(even.cmdByteOffset),
                                                 static_cast<uint32_t>(even.countByteOffset)});
                }
            bounds.push_back(static_cast<uint32_t>(builder.GetRangeCount()));
        }
        // Elision is off by default, so a valid ordering means that the call declared its pass.
        EXPECT_TRUE(ordering.IsValid()) << "frame " << f << " declared no scatter pass";
        frame.MarkOutput(ordering);
        frame.Execute();
        // As the frame spine does: the stats slot gets the frame's submission token.
        builder.OnFrameSubmitted(frame, frame.SubmissionToken());
        device.WaitForIdle();
    }
    builder.Shutdown();
    return counts;
}

// The counts of every frame after the cold frame 0.
std::vector<uint64_t> WarmFrames(const std::vector<uint64_t>& counts)
{
    return counts.empty() ? counts : std::vector<uint64_t>(counts.begin() + 1, counts.end());
}
} // namespace

// A warm scatter schedule asks for no memory: its per-call lists keep their storage from frame to frame,
// also when the slice count doubles, and when it drops and comes back.
TEST(RGGpuDriven, WarmScatterScheduleKeepsItsListsBetweenFrames)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!ScatterPipelineAvailable(*dev))
        GTEST_SKIP() << kScatterPipelineNotCreated;
    const BufferHandle visPhys = MakeVisibilityStandIn(*dev);
    ASSERT_TRUE(visPhys.IsValid());

    BatchRegistry manyBatches;
    for (uint32_t m = 0; m < kWarmMaterials; ++m)
        manyBatches.OnInstanceAdded(m, /*meshIndex=*/0u, /*mirrored=*/false);
    constexpr std::array<uint32_t, 6> kTwoSlices{2u, 2u, 2u, 2u, 2u, 2u};
    constexpr std::array<uint32_t, 6> kFourSlices{4u, 4u, 4u, 4u, 4u, 4u};
    constexpr std::array<uint32_t, 6> kDropAndBack{4u, 4u, 4u, 1u, 1u, 4u};
    const std::vector<uint64_t> two  = CountSchedulePerFrame(*dev, *scene, visPhys, manyBatches, kTwoSlices);
    const std::vector<uint64_t> four = CountSchedulePerFrame(*dev, *scene, visPhys, manyBatches, kFourSlices);
    const std::vector<uint64_t> back = CountSchedulePerFrame(*dev, *scene, visPhys, manyBatches, kDropAndBack);
    RecordProperty("ScheduleRequestsTwoSlices", ::testing::PrintToString(two));
    RecordProperty("ScheduleRequestsFourSlices", ::testing::PrintToString(four));
    RecordProperty("ScheduleRequestsDropAndBack", ::testing::PrintToString(back));
    const std::vector<uint64_t> none(kTwoSlices.size() - 1u, 0u);
    EXPECT_EQ(WarmFrames(two), none) << "requests per frame, two slices: " << ::testing::PrintToString(two);
    EXPECT_EQ(WarmFrames(four), none) << "requests per frame, four slices: " << ::testing::PrintToString(four);
    EXPECT_EQ(WarmFrames(back), none)
        << "requests per frame, four slices, then one, then four: " << ::testing::PrintToString(back);

    dev->DestroyBuffer(visPhys);
}

// With draw consolidation, as the engine schedules it, a warm scatter schedule also keeps the run
// layouts of its color and shadow tables, and each frame publishes the same consolidated ranges.
TEST(RGGpuDriven, WarmConsolidatedScatterScheduleKeepsItsRunLayoutsBetweenFrames)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!ScatterPipelineAvailable(*dev))
        GTEST_SKIP() << kScatterPipelineNotCreated;
    ASSERT_TRUE(PackagesLoad({kGroupCompactPackage}));
    {
        GPUDrawStreamBuilder probe(dev.get());
        ASSERT_TRUE(probe.Initialize());
        const bool compactReady = probe.GetOrCreateGroupCompactPipeline().IsValid();
        probe.Shutdown();
        if (!compactReady)
            GTEST_SKIP() << kGroupCompactPipelineNotCreated;
    }
    const BufferHandle visPhys = MakeVisibilityStandIn(*dev);
    ASSERT_TRUE(visPhys.IsValid());

    // Each material draws meshes 0 and 1, which share pool group 3: one run of two rows per material.
    constexpr uint32_t kMaterials = 8u;
    constexpr uint32_t kGroup     = 3u;
    BatchRegistry registry;
    for (uint32_t m = 0; m < kMaterials; ++m)
        for (uint32_t mesh = 0; mesh < 2u; ++mesh)
            registry.OnInstanceAdded(m, mesh, /*mirrored=*/false);
    const std::vector<uint32_t> meshOrdered{0u, 1u};
    const std::vector<uint32_t> orderedToGroup{kGroup, kGroup};
    const WarmScatterGroups groups{meshOrdered, orderedToGroup, kGroup, kMaterials};

    // One color slice and one shadow cascade, then the cascades drop and come back.
    constexpr std::array<uint32_t, 6> kColorAndCascade{2u, 2u, 2u, 2u, 2u, 2u};
    constexpr std::array<uint32_t, 6> kDropAndBack{4u, 4u, 4u, 1u, 1u, 4u};
    std::vector<std::vector<uint32_t>> bounds;
    const std::vector<uint64_t> two =
        CountSchedulePerFrame(*dev, *scene, visPhys, registry, kColorAndCascade, groups, &bounds);
    std::vector<std::vector<uint32_t>> backBounds;
    const std::vector<uint64_t> back =
        CountSchedulePerFrame(*dev, *scene, visPhys, registry, kDropAndBack, groups, &backBounds);
    RecordProperty("ScheduleRequestsConsolidatedTwoSlices", ::testing::PrintToString(two));
    RecordProperty("ScheduleRequestsConsolidatedDropAndBack", ::testing::PrintToString(back));
    const std::vector<uint64_t> none(two.size() - 1u, 0u);
    EXPECT_EQ(WarmFrames(two), none) << "requests per frame, consolidated, two slices: " << ::testing::PrintToString(two);
    EXPECT_EQ(WarmFrames(back), none)
        << "requests per frame, consolidated, four slices, then one, then four: " << ::testing::PrintToString(back);

    // The cold frame publishes one range of two draws per material and slice, under the group key. Each
    // later frame with the same slices publishes the same ranges at the same offsets: no run of an earlier
    // frame stays in a kept layout.
    ASSERT_EQ(bounds.size(), kColorAndCascade.size());
    ASSERT_EQ(backBounds.size(), kDropAndBack.size());
    for (size_t i = 0; i + 1 < bounds[0].size(); i += 3)
        EXPECT_EQ(bounds[0][i], 2u) << "range " << i / 3;
    EXPECT_EQ(bounds[0].back(), 2u * kMaterials);
    for (size_t f = 1; f < bounds.size(); ++f)
        EXPECT_EQ(bounds[f], bounds[0]) << "frame " << f << ": " << ::testing::PrintToString(bounds[f]);
    EXPECT_EQ(backBounds[4], backBounds[3]) << "one slice, frame 4";
    EXPECT_EQ(backBounds[5], backBounds[0]) << "four slices again, frame 5";

    dev->DestroyBuffer(visPhys);
}

namespace
{
// Schedules and executes frame `f` of one color slice and one shadow cascade of view 1 over `registry` with draw
// consolidation on. Returns {maxDrawCount, cmdByteOffset, countByteOffset} of each published range of the color
// slice and the cascade, for materials 0..groups.materials-1 and the single-sided depth class, then the range count.
std::vector<uint32_t> ScheduleColorAndCascadeFrame(GPUDrawStreamBuilder& builder, IDevice& device, RGFrame& frame,
                                                   GPUScene& scene, BufferHandle visibility, uint32_t f,
                                                   const BatchRegistry& registry,
                                                   std::span<const uint8_t> materialDepthClass,
                                                   const WarmScatterGroups& groups)
{
    frame.BeginFrame(f);
    const RGBuffer vis = frame.ImportExternalBuffer("Vis", visibility);
    const GPUScene::GPUSceneFrameRG sceneRG = scene.ImportFrameResources(frame);
    builder.BeginArenaFrame();
    constexpr std::array<uint8_t, 2> kCascades{GPUDrawStreamBuilder::kCascadeIndexNone, 0u};
    for (const uint8_t cascade : kCascades)
    {
        GPUDrawStreamBuilder::SliceRegistration slice{};
        slice.viewId                 = 1u;
        slice.cascadeIndex           = cascade;
        slice.table                  = cascade == GPUDrawStreamBuilder::kCascadeIndexNone
                                           ? GPUDrawStreamBuilder::SliceTable::Color
                                           : GPUDrawStreamBuilder::SliceTable::Shadow;
        slice.disableVisibilityCheck = true;
        builder.RegisterSlice(slice);
    }
    const RGBuffer ordering = builder.ScheduleUnifiedScatter(
        frame, "Still", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
        sceneRG.Meshes, registry, materialDepthClass, /*materialColorClass=*/{}, groups.meshPoolOrdered,
        groups.orderedToGroup, 8u, static_cast<uint32_t>(scene.GetMeshes().size()));
    EXPECT_TRUE(ordering.IsValid()) << "frame " << f << " declared no scatter pass";
    std::vector<uint32_t> bounds;
    for (const uint8_t cascade : kCascades)
        for (uint32_t m = 0; m <= groups.materials; ++m)
        {
            const uint32_t material =
                m < groups.materials ? m : GPUDrawStreamBuilder::kSharedDepthSingleSidedSentinel;
            const auto even =
                builder.FindBatchDrawRange(1u, cascade, material, groups.group, GPUDrawStreamBuilder::SlicePhase::A)
                    .even;
            bounds.insert(bounds.end(), {even.maxDrawCount, static_cast<uint32_t>(even.cmdByteOffset),
                                         static_cast<uint32_t>(even.countByteOffset)});
        }
    bounds.push_back(static_cast<uint32_t>(builder.GetRangeCount()));
    frame.MarkOutput(ordering);
    frame.Execute();
    builder.OnFrameSubmitted(frame, frame.SubmissionToken());
    device.WaitForIdle();
    return bounds;
}

// The ranges of one frame of a new builder, which builds its batch tables from the inputs given.
std::vector<uint32_t> FreshScheduleBounds(IDevice& device, GPUScene& scene, BufferHandle visibility,
                                          const BatchRegistry& registry, std::span<const uint8_t> materialDepthClass,
                                          const WarmScatterGroups& groups)
{
    GPUDrawStreamBuilder fresh(&device);
    EXPECT_TRUE(fresh.Initialize());
    FramePools pools(&device);
    RGFrame frame(&device, &pools.Persistent, &pools.Transient, &pools.Ring);
    std::vector<uint32_t> bounds =
        ScheduleColorAndCascadeFrame(fresh, device, frame, scene, visibility, 0u, registry, materialDepthClass, groups);
    fresh.Shutdown();
    return bounds;
}
} // namespace

// Over 300 frames in which the batch registry and the class maps do not change, the schedule builds its batch tables
// once and publishes the ranges of a schedule that builds them on that frame. A registry change and a depth class
// change each build them again, and the ranges follow.
TEST(RGGpuDriven, AStillRegistryBuildsItsBatchTablesOnce)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!ScatterPipelineAvailable(*dev))
        GTEST_SKIP() << kScatterPipelineNotCreated;
    ASSERT_TRUE(PackagesLoad({kGroupCompactPackage}));
    {
        GPUDrawStreamBuilder probe(dev.get());
        ASSERT_TRUE(probe.Initialize());
        const bool compactReady = probe.GetOrCreateGroupCompactPipeline().IsValid();
        probe.Shutdown();
        if (!compactReady)
            GTEST_SKIP() << kGroupCompactPipelineNotCreated;
    }
    const BufferHandle visPhys = MakeVisibilityStandIn(*dev);
    ASSERT_TRUE(visPhys.IsValid());

    constexpr uint32_t kMaterials   = 8u;
    constexpr uint32_t kGroup       = 3u;
    constexpr uint32_t kStillFrames = 300u;
    BatchRegistry registry;
    for (uint32_t m = 0; m < kMaterials; ++m)
        for (uint32_t mesh = 0; mesh < 2u; ++mesh)
            registry.OnInstanceAdded(m, mesh, /*mirrored=*/false);
    const std::vector<uint32_t> meshOrdered{0u, 1u};
    const std::vector<uint32_t> orderedToGroup{kGroup, kGroup};
    const WarmScatterGroups groups{meshOrdered, orderedToGroup, kGroup, kMaterials};
    std::vector<uint8_t> depthClass(kMaterials, static_cast<uint8_t>(MaterialDepthClass::MaterialDependent));

    GPUDrawStreamBuilder kept(dev.get());
    ASSERT_TRUE(kept.Initialize());
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    std::vector<uint32_t> keptBounds;
    for (uint32_t f = 0; f < kStillFrames; ++f)
        keptBounds = ScheduleColorAndCascadeFrame(kept, *dev, frame, *scene, visPhys, f, registry, depthClass, groups);
    const uint64_t stillBuilds = kept.GetBatchTableBuildCount();
    RecordProperty("BatchTableBuildsOver300StillFrames", static_cast<int>(stillBuilds));
    EXPECT_EQ(stillBuilds, 1u) << "batch table builds over " << kStillFrames << " still frames";

    std::vector<uint32_t> expected = FreshScheduleBounds(*dev, *scene, visPhys, registry, depthClass, groups);
    EXPECT_EQ(keptBounds, expected) << "kept tables publish other ranges than built ones";

    registry.OnInstanceAdded(0u, 0u, /*mirrored=*/false);
    keptBounds = ScheduleColorAndCascadeFrame(kept, *dev, frame, *scene, visPhys, kStillFrames, registry, depthClass, groups);
    EXPECT_EQ(kept.GetBatchTableBuildCount(), 2u) << "a registry change";
    expected = FreshScheduleBounds(*dev, *scene, visPhys, registry, depthClass, groups);
    EXPECT_EQ(keptBounds, expected) << "after a registry change";

    depthClass[1] = static_cast<uint8_t>(MaterialDepthClass::EligibleSingleSided);
    keptBounds =
        ScheduleColorAndCascadeFrame(kept, *dev, frame, *scene, visPhys, kStillFrames + 1u, registry, depthClass, groups);
    EXPECT_EQ(kept.GetBatchTableBuildCount(), 3u) << "a depth class change";
    expected = FreshScheduleBounds(*dev, *scene, visPhys, registry, depthClass, groups);
    EXPECT_EQ(keptBounds, expected) << "after a depth class change";

    kept.Shutdown();
    dev->DestroyBuffer(visPhys);
}

namespace
{
// Frames of ScheduleColorAndCascadeFrame with elision on, over inputs that the test changes in place.
struct ElidingScatterFrames
{
    // More frames than the scatter gate needs to settle (three).
    static constexpr uint32_t kFramesToSettle = 8u;

    GPUDrawStreamBuilder&    Builder;
    IDevice&                 Device;
    RGFrame&                 Frame;
    GPUScene&                Scene;
    BufferHandle             Visibility;
    const BatchRegistry&     Registry;
    std::span<const uint8_t> DepthClass;
    const WarmScatterGroups& Groups;
    uint32_t                 NextFrame = 0u;

    void Run()
    {
        ScheduleColorAndCascadeFrame(Builder, Device, Frame, Scene, Visibility, NextFrame++, Registry, DepthClass,
                                     Groups);
    }

    void ExpectSettled(const char* when)
    {
        const uint64_t skipped = Builder.GetElisionStats().Skipped;
        for (uint32_t i = 0; i < kFramesToSettle; ++i)
            Run();
        EXPECT_GT(Builder.GetElisionStats().Skipped, skipped) << "the scatter did not settle " << when;
    }

    void ExpectDispatchAfter(const char* change)
    {
        const uint64_t skipped    = Builder.GetElisionStats().Skipped;
        const uint64_t recomputes = Builder.GetScatterRecomputeCount();
        const uint64_t builds     = Builder.GetBatchTableBuildCount();
        Run();
        EXPECT_EQ(Builder.GetBatchTableBuildCount(), builds + 1u) << change << " built no new tables";
        EXPECT_EQ(Builder.GetElisionStats().Skipped, skipped) << "the frame after " << change << " skipped";
        EXPECT_EQ(Builder.GetScatterRecomputeCount(), recomputes + 1u) << change;
    }
};
} // namespace

// With elision on and the epochs constant, the scatter settles and skips. A change of the depth class map, and then of
// the group map, gives new batch tables with the same sizes, so the next frame must dispatch again.
TEST(RGGpuDriven, ASettledScatterDispatchesAgainWhenItsBatchTablesChange)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!ScatterPipelineAvailable(*dev))
        GTEST_SKIP() << kScatterPipelineNotCreated;
    ASSERT_TRUE(PackagesLoad({kGroupCompactPackage}));
    {
        GPUDrawStreamBuilder probe(dev.get());
        ASSERT_TRUE(probe.Initialize());
        const bool compactReady = probe.GetOrCreateGroupCompactPipeline().IsValid();
        probe.Shutdown();
        if (!compactReady)
            GTEST_SKIP() << kGroupCompactPipelineNotCreated;
    }
    const BufferHandle visPhys = MakeVisibilityStandIn(*dev);
    ASSERT_TRUE(visPhys.IsValid());

    constexpr uint32_t kMaterials = 8u;
    constexpr uint32_t kGroup     = 3u;
    BatchRegistry registry;
    for (uint32_t m = 0; m < kMaterials; ++m)
        for (uint32_t mesh = 0; mesh < 2u; ++mesh)
            registry.OnInstanceAdded(m, mesh, /*mirrored=*/false);
    const std::vector<uint32_t> meshOrdered{0u, 1u};
    std::vector<uint32_t> orderedToGroup{kGroup, kGroup + 1u};
    const WarmScatterGroups groups{meshOrdered, orderedToGroup, kGroup, kMaterials};
    std::vector<uint8_t> depthClass(kMaterials, static_cast<uint8_t>(MaterialDepthClass::MaterialDependent));
    depthClass[1] = static_cast<uint8_t>(MaterialDepthClass::EligibleSingleSided);

    GPUDrawStreamBuilder builder(dev.get());
    ASSERT_TRUE(builder.Initialize());
    ElisionFrameContext context{};
    context.AllowElision = true;
    builder.SetElisionFrameContext(context);
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    ElidingScatterFrames frames{builder, *dev, frame, *scene, visPhys, registry, depthClass, groups};

    frames.ExpectSettled("at the start");
    std::swap(depthClass[1], depthClass[2]);
    frames.ExpectDispatchAfter("a depth class change");
    frames.ExpectSettled("after the depth class change");
    std::swap(orderedToGroup[0], orderedToGroup[1]);
    frames.ExpectDispatchAfter("a group map change");

    builder.Shutdown();
    dev->DestroyBuffer(visPhys);
}

// The culling gate keeps its input record between frames, so a warm elided EndFrame of one view with no cascade group
// asks for no memory.
TEST(RGGpuDriven, WarmElidedCullingEndFrameAsksForNoMemory)
{
    RG_REQUIRE_DEVICE(dev);
    ASSERT_TRUE(PackagesLoad({"Shaders/frustum_culling.shaderpkg"}));
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_NE(scene, nullptr);
    auto pipeline = GPUCullingFactory::CreateBalanced(dev.get());
    ASSERT_NE(pipeline, nullptr);
    using GameEngine::Memory::AllocationCountScope;
    using GameEngine::Memory::CountWindow;

    ElisionFrameContext elisionContext{};
    elisionContext.AllowElision = true;
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    constexpr uint64_t kFrames = 12u;
    std::vector<uint64_t> elidedRequests;
    for (uint64_t frameIndex = 0; frameIndex < kFrames; ++frameIndex)
    {
        frame.BeginFrame(frameIndex);
        pipeline->SetElisionFrameContext(elisionContext);
        pipeline->BeginFrame(&frame, scene.get());
        pipeline->SubmitView(MakeView(/*viewId=*/7, /*instances=*/8));
        uint64_t requests = 0;
        {
            const AllocationCountScope endFrame(CountWindow::ThisThread);
            pipeline->EndFrame();
            requests = endFrame.Count();
        }
        if (pipeline->WasElidedThisFrame())
            elidedRequests.push_back(requests);

        BufferDesc bufferDesc{};
        bufferDesc.size = 256;
        bufferDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        const RGBuffer out = frame.CreateBuffer("Out", bufferDesc);
        frame.AddComputePass("Consumer", 0,
                             [&pipeline, out](RGPassBuilder& builder)
                             {
                                 builder.Read(pipeline->GetVisibilityRG());
                                 builder.Write(out);
                             },
                             [](RGContext&) {});
        frame.MarkOutput(out);
        frame.Execute();
        pipeline->OnFrameSubmitted(frame, frame.SubmissionToken());
        dev->WaitForIdle();
    }
    RecordProperty("EndFrameRequestsOfElidedFrames", ::testing::PrintToString(elidedRequests));
    ASSERT_GE(elidedRequests.size(), 2u) << "control: the culling inputs settled and the frames were elided";
    EXPECT_EQ(elidedRequests, std::vector<uint64_t>(elidedRequests.size(), 0u))
        << "requests of each elided EndFrame: " << ::testing::PrintToString(elidedRequests);
}

// A culling EndFrame of one view and its cascade group lays out the group's slices in the storage of the last frame,
// so a warm EndFrame that culls asks for no memory. Frames of one view and of two views alternate, so the group's
// first slice moves: each frame publishes slices that do not overlap, and the ranges of the first frame of its shape.
TEST(RGGpuDriven, WarmCullingEndFrameWithACascadeGroupAsksForNoMemory)
{
    RG_REQUIRE_DEVICE(dev);
    ASSERT_TRUE(PackagesLoad({"Shaders/frustum_culling.shaderpkg"}));
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_NE(scene, nullptr);
    auto pipeline = GPUCullingFactory::CreateBalanced(dev.get());
    ASSERT_NE(pipeline, nullptr);
    using GameEngine::Memory::AllocationCountScope;
    using GameEngine::Memory::CountWindow;

    ElisionFrameContext elisionContext{};
    elisionContext.AllowElision = false;
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    constexpr uint64_t kFrames = 8u;
    // Frames 0 and 1 are the first of each shape: EndFrame grows its kept layout and range lists to hold them.
    constexpr uint64_t kFirstWarmFrame = 2u;
    std::vector<uint64_t> requests;
    std::vector<std::vector<uint32_t>> published;
    for (uint64_t frameIndex = 0; frameIndex < kFrames; ++frameIndex)
    {
        frame.BeginFrame(frameIndex);
        pipeline->SetElisionFrameContext(elisionContext);
        pipeline->BeginFrame(&frame, scene.get());
        pipeline->SubmitView(MakeView(/*viewId=*/7, /*instances=*/8));
        if (frameIndex % 2 == 1)
            pipeline->SubmitView(MakeView(/*viewId=*/8, /*instances=*/8)); // the group's first slice moves
        CascadeCullingGroup group{};
        group.viewId = 7;
        group.cascadeCount = 2;
        group.instanceCount = 8;
        pipeline->SubmitCascadeGroup(group);
        {
            const AllocationCountScope endFrame(CountWindow::ThisThread);
            pipeline->EndFrame();
            requests.push_back(endFrame.Count());
        }
        EXPECT_FALSE(pipeline->WasElidedThisFrame()) << "control: frame " << frameIndex << " culls";
        std::vector<uint32_t>& ranges = published.emplace_back();
        for (const ViewVisibilityRange& range : pipeline->GetViewVisibilityRanges())
            ranges.insert(ranges.end(), {static_cast<uint32_t>(range.viewId), range.cascadeIndex, range.slicePhase,
                                         range.visibilityOffset, range.visibilityCount});

        BufferDesc bufferDesc{};
        bufferDesc.size = 256;
        bufferDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        const RGBuffer out = frame.CreateBuffer("Out", bufferDesc);
        frame.AddComputePass("Consumer", 0,
                             [&pipeline, out](RGPassBuilder& builder)
                             {
                                 builder.Read(pipeline->GetVisibilityRG());
                                 builder.Write(out);
                             },
                             [](RGContext&) {});
        frame.MarkOutput(out);
        frame.Execute();
        pipeline->OnFrameSubmitted(frame, frame.SubmissionToken());
        dev->WaitForIdle();
    }
    RecordProperty("EndFrameRequestsWithACascadeGroup", ::testing::PrintToString(requests));
    constexpr size_t kRangeFields = 5;
    constexpr size_t kOffsetField = 3;
    constexpr size_t kCountField = 4;
    ASSERT_EQ(published[0].size(), 3 * kRangeFields) << "control: the view's slice and the group's two cascade slices";
    ASSERT_EQ(published[1].size(), 4 * kRangeFields) << "control: two views' slices and the group's two slices";
    for (size_t frameIndex = 0; frameIndex < published.size(); ++frameIndex)
    {
        const std::vector<uint32_t>& ranges = published[frameIndex];
        for (size_t next = kRangeFields; next < ranges.size(); next += kRangeFields)
        {
            const size_t previous = next - kRangeFields;
            EXPECT_GE(ranges[next + kOffsetField], ranges[previous + kOffsetField] + ranges[previous + kCountField])
                << "frame " << frameIndex << ": slice " << next / kRangeFields << " overlaps the slice before it";
        }
        if (frameIndex >= 2)
            EXPECT_EQ(ranges, published[frameIndex % 2]) << "frame " << frameIndex << ": the ranges of its shape";
    }
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    const std::vector<uint64_t> warm(requests.begin() + kFirstWarmFrame, requests.end());
    EXPECT_EQ(warm, std::vector<uint64_t>(warm.size(), 0u))
        << "requests of each EndFrame: " << ::testing::PrintToString(requests);
}

namespace
{
// The heap requests of one transient set from `setDesc`, one fill of the first `bytes` of `buffer` and one memory
// barrier, on the command list of `context`.
uint64_t CountDeviceWorkRequests(RGContext& context, const DescriptorSetDesc& setDesc, RGBuffer buffer, size_t bytes)
{
    using GameEngine::Memory::AllocationCountScope;
    using GameEngine::Memory::CountWindow;
    const AllocationCountScope requests(CountWindow::ThisThread);
    context.GetDevice()->CreateDescriptorSet(setDesc);
    context.Cmd->FillBuffer(context.GetBuffer(buffer), 0, bytes, 0u);
    context.Cmd->Barrier(ResourceBarrier::CreateMemoryBarrier(static_cast<uint64_t>(PipelineStageMask::Transfer),
                                                              static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                                                              static_cast<uint64_t>(ResourceAccessMask::TransferWrite),
                                                              static_cast<uint64_t>(ResourceAccessMask::ShaderRead)));
    return requests.Count();
}
} // namespace

// The warm frustum and two HZB dispatches ask for no memory for set descriptions or declaration.
// The recording allowance per dispatch is one transient set, one fill and one barrier on the same command list.
TEST(RGGpuDriven, WarmCullingDispatchesAskNoMemoryForTheirSetDescriptions)
{
    RG_REQUIRE_DEVICE(dev);
    ASSERT_TRUE(PackagesLoad({"Shaders/frustum_culling.shaderpkg", "Shaders/hzb_culling.shaderpkg"}));
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUCullingPipeline::SetHzbCullingShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_NE(scene, nullptr);
    constexpr uint32_t kInstances = 8u;
    for (uint32_t instanceIndex = 0; instanceIndex < kInstances; ++instanceIndex)
        scene->AddInstance(GPUInstance{});
    auto pipeline = GPUCullingFactory::CreateBalanced(dev.get());
    ASSERT_NE(pipeline, nullptr);
    using GameEngine::Memory::AllocationCountScope;
    using GameEngine::Memory::CountWindow;

    TextureDesc pyramidDesc{};
    pyramidDesc.width = pyramidDesc.height = pyramidDesc.depth = 1u;
    pyramidDesc.mipLevels = pyramidDesc.arrayLayers = pyramidDesc.sampleCount = 1u;
    pyramidDesc.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    pyramidDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    pyramidDesc.debugName = "Test.HZB";
    const TextureHandle pyramid = dev->CreateTexture(pyramidDesc);
    ASSERT_TRUE(pyramid.IsValid());
    constexpr uint32_t kOutBytes = 256u;
    BufferDesc outDesc{};
    outDesc.size = kOutBytes;
    outDesc.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferDst);
    // A set description that the test keeps, as each culling owner keeps one for its dispatch.
    DescriptorSetLayoutDesc probeLayout{};
    DescriptorBinding probeBinding{};
    probeBinding.type = DescriptorType::StorageBuffer;
    probeBinding.shaderStages = kShaderStageCompute;
    probeLayout.bindings.push_back(probeBinding);
    const DescriptorSetDesc probeSetDesc{probeLayout, "Test.Probe_DS0", true};

    constexpr uint32_t kFrustumView = 7u;
    constexpr uint32_t kOcclusionView = 9u;
    constexpr const char* kCullingDispatches[] = {"GPUCulling.View7.C255", "GPUCulling.View9.C252",
                                                  "GPUCulling.View9.C253"};
    constexpr uint64_t kCullingDispatchCount = std::size(kCullingDispatches);
    // The device keeps the transient sets of each frame slot, so each slot grows its storage in its first frame:
    // the warm-up is the device's frames in flight. The first frame also creates the culling's buffers.
    const uint64_t warmUpFrames = dev->GetFramesInFlight();
    constexpr uint64_t kMeasuredFrames = 5u;
    const uint64_t frameCount = warmUpFrames + kMeasuredFrames;
    struct FrameRequests
    {
        uint64_t Declare = 0;
        uint64_t Record = 0;
        uint64_t DeviceAllowance = 0; // one transient set from a kept description, one fill and one barrier
        bool Recorded = false;
    };
    std::vector<FrameRequests> requests;
    requests.reserve(frameCount);
    std::optional<AllocationCountScope> recordWindow;
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    for (uint64_t frameIndex = 0; frameIndex < frameCount; ++frameIndex)
    {
        FrameRequests& frameRequests = requests.emplace_back();
        // The device's frame begins and ends around the render graph's frame, as in a real frame, so the slot's
        // transient sets rewind.
        ASSERT_TRUE(dev->BeginFrame());
        frame.BeginFrame(frameIndex);
        const RGTexture hzb =
            frame.ImportExternalTexture("Test.HZB", pyramid, ResourceState::Common, TextureFormat::R32_FLOAT, 1u, 1u);
        // Each culling dispatch reads the instances, so it records after the pass that opens the window.
        const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);
        frame.AddPass("OpenRecordWindow", 0, [&sceneRG](RGPassBuilder& builder) { builder.Write(sceneRG.Instances); },
                      [&recordWindow](RGContext&) { recordWindow.emplace(CountWindow::ThisThread); });
        {
            const AllocationCountScope declare(CountWindow::ThisThread);
            pipeline->BeginFrame(&frame, scene.get());
            pipeline->SubmitView(MakeView(kFrustumView, kInstances));
            ViewCullingInput occlusionView = MakeView(kOcclusionView, kInstances);
            occlusionView.reserveOcclusionSlice = true;
            pipeline->SubmitView(occlusionView);
            pipeline->EndFrame();
            pipeline->ScheduleOcclusionCullPass(frame, scene.get(), kOcclusionView, hzb, /*hzbMipCount=*/1u);
            frameRequests.Declare = declare.Count();
        }
        // The pass that closes the window reads what each culling dispatch writes, so it records after them.
        const RGBuffer out = frame.CreateBuffer("Out", outDesc);
        frame.AddPass("CloseRecordWindow", 0,
                      [&pipeline, out](RGPassBuilder& builder)
                      {
                          builder.Read(pipeline->GetVisibilityRG());
                          builder.Write(out, RGBufferWrite::CopyDst);
                      },
                      [&recordWindow, &frameRequests, &probeSetDesc, out](RGContext& context)
                      {
                          if (!recordWindow)
                              return;
                          frameRequests.Record = recordWindow->Count();
                          frameRequests.Recorded = true;
                          recordWindow.reset();
                          frameRequests.DeviceAllowance =
                              CountDeviceWorkRequests(context, probeSetDesc, out, kOutBytes);
                      });
        frame.MarkOutput(out);
        frame.Execute();
        pipeline->OnFrameSubmitted(frame, frame.SubmissionToken());
        dev->WaitForIdle();
        dev->Present();

        const int open = PosOf(frame.Graph(), RGQuery::Exact{"OpenRecordWindow"});
        const int close = PosOf(frame.Graph(), RGQuery::Exact{"CloseRecordWindow"});
        for (const char* dispatch : kCullingDispatches)
        {
            const int position = PosOf(frame.Graph(), RGQuery::Exact{dispatch});
            ASSERT_GE(position, 0) << "frame " << frameIndex << " did not schedule " << dispatch;
            EXPECT_LT(open, position) << "frame " << frameIndex << ": " << dispatch << " records before the window";
            EXPECT_LT(position, close) << "frame " << frameIndex << ": " << dispatch << " records after the window";
        }
    }
    dev->DestroyTexture(pyramid);

    std::vector<uint64_t> declareRequests;
    std::vector<uint64_t> recordRequests;
    std::vector<uint64_t> deviceAllowances;
    for (const FrameRequests& frameRequests : requests)
    {
        declareRequests.push_back(frameRequests.Declare);
        recordRequests.push_back(frameRequests.Record);
        deviceAllowances.push_back(frameRequests.DeviceAllowance);
    }
    RecordProperty("DeclareRequestsOfEachFrame", ::testing::PrintToString(declareRequests));
    RecordProperty("RecordRequestsOfEachFrame", ::testing::PrintToString(recordRequests));
    RecordProperty("DeviceAllowanceOfEachFrame", ::testing::PrintToString(deviceAllowances));
    if (const std::string_view why = GameEngine::Rendering::Testing::ValidationLayerCountSkipReason(*dev); !why.empty())
        GTEST_SKIP() << why;
    for (uint64_t frameIndex = warmUpFrames; frameIndex < frameCount; ++frameIndex)
    {
        const FrameRequests& warm = requests[frameIndex];
        ASSERT_TRUE(warm.Recorded) << "control: frame " << frameIndex << " opened and closed the record window";
        EXPECT_EQ(warm.Declare, 0u) << "frame " << frameIndex << ": requests of the culling declaration";
        EXPECT_LE(warm.Record, kCullingDispatchCount * warm.DeviceAllowance)
            << "frame " << frameIndex << ": the record of " << kCullingDispatchCount << " culling dispatches asks "
            << warm.Record << " times; one transient set, one fill and one barrier ask " << warm.DeviceAllowance
            << " times";
    }
}

// A scatter pass that runs after the next BeginArenaFrame logs the rule, runs no dispatch and zeroes its count
// range, which frame 0 seeds. Frames 1, 2 and 4 break the rule; frame 2 is latched and frame 3 re-arms the log.
// The small scene's scatter also writes 0 there, so the test does not tell a skipped dispatch from a run one.
TEST(RGGpuDriven, ScatterPassAfterTheNextArenaFrameLogsTheRuleAndZeroesItsCount)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!ScatterPipelineAvailable(*dev))
        GTEST_SKIP() << kScatterPipelineNotCreated;
    const BufferHandle visPhys = MakeVisibilityStandIn(*dev);
    ASSERT_TRUE(visPhys.IsValid());
    const BufferHandle countRead = dev->CreateReadbackBuffer(sizeof(uint32_t), "LateScatter.CountReadback");
    ASSERT_TRUE(countRead.IsValid());
    BatchRegistry registry;
    registry.OnInstanceAdded(0u, /*meshIndex=*/0u, /*mirrored=*/false);

    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* sinkPtr = sink.get();
    auto refusals = std::make_shared<std::atomic<int>>(0);
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [refusals](const Logger::LogMessage& message)
        {
            if (message.Message.find("scatter pass ran after the next BeginArenaFrame") != std::string::npos)
                refusals->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));
    std::array<uint32_t, 5> counts{~0u, ~0u, ~0u, ~0u, ~0u};
    {
        GPUDrawStreamBuilder builder(dev.get());
        ASSERT_TRUE(builder.Initialize());
        FramePools pools(dev.get());
        RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        for (uint32_t f = 0; f < counts.size(); ++f)
        {
            const bool late = f == 1u || f == 2u || f == 4u;
            frame.BeginFrame(f);
            const RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
            const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);
            builder.BeginArenaFrame();
            GPUDrawStreamBuilder::SliceRegistration slice{};
            slice.viewId                 = 1u;
            slice.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
            slice.disableVisibilityCheck = true;
            builder.RegisterSlice(slice);
            const RGBuffer ordering = builder.ScheduleUnifiedScatter(
                frame, late ? "Late" : "OnTime", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
                sceneRG.Meshes, registry, /*materialDepthClass=*/{}, /*materialColorClass=*/{}, {}, {}, 8u,
                static_cast<uint32_t>(scene->GetMeshes().size()));
            ASSERT_TRUE(ordering.IsValid()) << "frame " << f << " declared no scatter pass, so this proves nothing";
            const GPUDrawStreamBuilder::BatchDrawRange range = builder.FindBatchDrawRange(
                1u, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 0u, GPUDrawStreamBuilder::SlicePhase::A);
            ASSERT_TRUE(range.even.IsPresent()) << "frame " << f << " published no range for the call";
            const RGBuffer read = frame.ImportExternalBuffer("CountRead", countRead);
            frame.AddPass(
                "ReadCount", 0,
                [&](RGPassBuilder& p)
                {
                    p.Read(ordering);
                    p.Write(read, RGBufferWrite::CopyDst);
                },
                [countBuffer = range.countBuffer, offset = range.even.countByteOffset, countRead,
                 seed = f == 0u](RGContext& ctx)
                {
                    // Frame 0 leaves a sentinel in the count word, so frame 1 reads 0 only when its pass zeroes it.
                    // The fill comes after the scatter pass's dispatch writes and stats copy read of that word.
                    if (seed)
                    {
                        ctx.Cmd->Barrier(ResourceBarrier::CreateMemoryBarrier(
                            static_cast<uint64_t>(PipelineStageMask::Transfer)
                                | static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                            static_cast<uint64_t>(PipelineStageMask::Transfer),
                            static_cast<uint64_t>(ResourceAccessMask::TransferWrite)
                                | static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
                            static_cast<uint64_t>(ResourceAccessMask::TransferWrite)));
                        ctx.Cmd->FillBuffer(countBuffer, offset, sizeof(uint32_t), kLateCountSentinel);
                    }
                    // The graph does not track the count buffer, so make the earlier writes visible to the copy.
                    ctx.Cmd->Barrier(ResourceBarrier::CreateMemoryBarrier(
                        static_cast<uint64_t>(PipelineStageMask::Transfer)
                            | static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                        static_cast<uint64_t>(PipelineStageMask::Transfer),
                        static_cast<uint64_t>(ResourceAccessMask::TransferWrite)
                            | static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
                        static_cast<uint64_t>(ResourceAccessMask::TransferRead)));
                    ctx.Cmd->CopyBuffer(countBuffer, countRead, sizeof(uint32_t), offset, 0);
                });
            if (late)
                builder.BeginArenaFrame(); // breaks the rule: the next arena frame begins before the graph executes
            frame.MarkOutput(read);
            frame.Execute();
            builder.OnFrameSubmitted(frame, frame.SubmissionToken());
            dev->WaitForIdle();
            const auto* mapped = static_cast<const uint32_t*>(dev->MapBuffer(countRead));
            ASSERT_NE(mapped, nullptr);
            counts[f] = *mapped;
            dev->UnmapBuffer(countRead);
        }
        builder.Shutdown();
    }
    Logger::Log::Flush();
    sinkPtr->UnregisterCallback(callbackId);
    EXPECT_EQ(counts[0], kLateCountSentinel) << "the copy must read the seeded word, else the next check proves nothing";
    EXPECT_EQ(counts[1], 0u) << "the late scatter pass must zero the call's count range, which its draws read";
    EXPECT_EQ(refusals->load(), 2) << "the late scatter pass logs the rule at frames 1 and 4 only: frame 2 is latched";

    dev->DestroyBuffer(countRead);
    dev->DestroyBuffer(visPhys);
}

namespace
{
// A stand-in for the phase-B draws: an indirect dispatch reads the phase-B count at the indirect stage, as
// DrawIndexedIndirectCount reads it. The kernel writes ten words of `Sink` only, at any group count.
struct PhaseBCountReader
{
    PipelineHandle Pipeline{};
    DescriptorSetHandle Set{};
    BufferHandle Sink{};
};

// One frame of the editor's scatter calls for `viewCount` Scene views: the world call, the first view's phase-B
// call and its consumer. Nothing reads the frame's completion: a read of a timeline value tells the validation
// layer that the frame finished.
void SubmitViewScatterFrame(GPUDrawStreamBuilder& builder, RGFrame& frame, const GPUScene& scene,
                            BufferHandle visibility, const BatchRegistry& registry, const PhaseBCountReader& reader,
                            uint32_t frameIndex, uint32_t viewCount)
{
    frame.BeginFrame(frameIndex);
    const RGBuffer vis = frame.ImportExternalBuffer("Vis", visibility);
    const GPUScene::GPUSceneFrameRG sceneRG = scene.ImportFrameResources(frame);
    builder.BeginArenaFrame();
    // The registry draws mesh 0 only, in pool group 0. The group map turns the compaction on.
    constexpr std::array<uint32_t, 1> kMeshPoolOrdered{0u};
    constexpr std::array<uint32_t, 1> kOrderedToGroup{0u};
    const auto schedule = [&](const char* suffix)
    {
        return builder.ScheduleUnifiedScatter(frame, suffix, /*rgPassPhase=*/0, vis, sceneRG.Instances,
                                              sceneRG.ScatterHot, sceneRG.FarSpheres, sceneRG.Meshes, registry,
                                              /*materialDepthClass=*/{}, /*materialColorClass=*/{}, kMeshPoolOrdered,
                                              kOrderedToGroup, 8u,
                                              static_cast<uint32_t>(scene.GetMeshes().size()));
    };
    GPUDrawStreamBuilder::SliceRegistration slice{};
    slice.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
    slice.disableVisibilityCheck = true;
    for (uint32_t view = 1u; view <= viewCount; ++view)
    {
        slice.viewId = view;
        builder.RegisterSlice(slice);
    }
    const RGBuffer ordering = schedule("World");
    ASSERT_TRUE(ordering.IsValid()) << "frame " << frameIndex << " declared no world scatter";
    slice.viewId = 1u;
    slice.phase  = GPUDrawStreamBuilder::SlicePhase::B;
    builder.RegisterSlice(slice);
    ASSERT_TRUE(schedule("World.B").IsValid()) << "frame " << frameIndex << " declared no phase-B scatter";
    const GPUDrawStreamBuilder::BatchDrawRange range = builder.FindBatchDrawRange(
        1u, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 0u, GPUDrawStreamBuilder::SlicePhase::B);
    ASSERT_TRUE(range.even.IsPresent()) << "frame " << frameIndex << " published no phase-B range";
    const RGBuffer sink = frame.ImportExternalBuffer("PhaseBCountRead.Sink", reader.Sink);
    frame.AddPass(
        "PhaseBCountRead", 0,
        [&](RGPassBuilder& p)
        {
            p.Read(ordering, RGBufferRead::Indirect);
            p.Write(sink);
        },
        [countBuffer = range.countBuffer, offset = range.even.countByteOffset, reader](RGContext& ctx)
        {
            ctx.Cmd->SetPipeline(reader.Pipeline);
            ctx.Cmd->BindDescriptorSet(0, reader.Set, reader.Pipeline);
            ctx.Cmd->DispatchIndirect(countBuffer, offset);
        });
    frame.MarkOutput(sink);
    frame.Execute();
}
} // namespace

// A switch from one Scene view to four grows the world call's cursor range over the range that the frame before
// read with the phase-B stats copy and count read. Both frames are in flight, so only a barrier between them orders
// those reads before the clear. Each call runs the scatter, the row sums, the compaction and the stats copy.
// An unsubmitted hazard first proves that synchronization validation runs.
TEST(RGGpuDriven, AViewCountChangeReusesTheScatterArenaWithoutASynchronizationHazard)
{
    const Tests::ScopedEnvVar syncValidation("GE_VK_SYNC_VALIDATION", "1");
    const Tests::ScopedEnvVar noValidationAssert("GE_VK_VALIDATION_ASSERT", "0");
    DeviceDesc desc{};
    desc.preferredAPI           = GraphicsAPI::Vulkan;
    desc.enableDynamicRendering = true;
    desc.enableSwapchain        = false;
    desc.enableDebugLayer       = true;
    std::unique_ptr<IDevice> dev = DeviceFactory::CreateDevice(desc);
    if (!dev || !dev->Initialize(desc))
        GTEST_SKIP() << "no headless device available";
    if (!dev->GetValidationStats().Enabled)
        GTEST_SKIP() << "VK_LAYER_KHRONOS_validation is unavailable";

    BufferDesc controlDesc{};
    controlDesc.size      = 16;
    controlDesc.usage     = static_cast<uint32_t>(BufferUsage::TransferDst);
    controlDesc.debugName = "ScatterSyncValidation.PositiveControl";
    const BufferHandle control = dev->CreateBuffer(controlDesc);
    ASSERT_TRUE(control.IsValid());
    dev->ResetValidationStats();
    {
        auto cmd = dev->CreateCommandList(IDevice::QueueType::Graphics);
        ASSERT_TRUE(cmd);
        cmd->Begin();
        cmd->FillBuffer(control, 0, controlDesc.size, 0u);
        cmd->FillBuffer(control, 0, sizeof(uint32_t), 0u);
        cmd->End();
    }
    dev->DestroyBuffer(control);
    bool controlDetected = false;
    for (const ValidationVuidStat& entry : dev->GetValidationStats().Vuids)
        controlDetected |= entry.Vuid == "SYNC-HAZARD-WRITE-AFTER-WRITE";
    if (!controlDetected)
        GTEST_SKIP() << "synchronization validation did not detect the unsubmitted positive control";
    dev->ResetValidationStats();

    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    ASSERT_TRUE(ScatterPackagesLoad());
    ASSERT_TRUE(PackagesLoad({kGroupCompactPackage}));
    if (!ScatterPipelineAvailable(*dev))
        GTEST_SKIP() << kScatterPipelineNotCreated;
    const BufferHandle visPhys = MakeVisibilityStandIn(*dev);
    ASSERT_TRUE(visPhys.IsValid());
    BatchRegistry registry;
    registry.OnInstanceAdded(0u, /*meshIndex=*/0u, /*mirrored=*/false);

    PhaseBCountReader reader;
    reader.Pipeline = Tests::CreateStorageComputePipeline(*dev, "minimal_test.comp.spv", "PhaseBCountRead");
    ASSERT_TRUE(reader.Pipeline.IsValid()) << "minimal_test.comp.spv did not load or the device refused it";
    reader.Sink = MakeVisibilityStandIn(*dev);
    ASSERT_TRUE(reader.Sink.IsValid());
    DescriptorSetDesc setDesc{};
    setDesc.layout.bindings.push_back(DescriptorBinding{0u, DescriptorType::StorageBuffer, 1u, kShaderStageCompute});
    setDesc.debugName = "PhaseBCountRead.Set";
    reader.Set = dev->CreateDescriptorSet(setDesc);
    ASSERT_TRUE(reader.Set.IsValid());
    dev->UpdateStorageBufferBinding(reader.Set, 0u, reader.Sink, 0u, 4096u);
    {
        GPUDrawStreamBuilder builder(dev.get());
        ASSERT_TRUE(builder.Initialize());
        // One graph for each frame: a graph reads its own timeline before it submits, which retires its last frame.
        constexpr std::array<uint32_t, 3> kViewCounts{1u, 4u, 1u};
        std::array<std::optional<FramePools>, kViewCounts.size()> pools;
        std::array<std::optional<RGFrame>, kViewCounts.size()> frames;
        for (uint32_t f = 0; f < kViewCounts.size(); ++f)
        {
            pools[f].emplace(dev.get());
            frames[f].emplace(dev.get(), &pools[f]->Persistent, &pools[f]->Transient, &pools[f]->Ring);
            SubmitViewScatterFrame(builder, *frames[f], *scene, visPhys, registry, reader, f, kViewCounts[f]);
            RecordProperty("BarriersFrame" + std::to_string(f), static_cast<int>(frames[f]->Stats().BarriersEmitted));
        }
        dev->WaitForIdle();
        builder.Shutdown();
    }
    dev->DestroyDescriptorSet(reader.Set);
    dev->DestroyPipeline(reader.Pipeline);
    dev->DestroyBuffer(reader.Sink);
    dev->DestroyBuffer(visPhys);

    const ValidationStats validation = dev->GetValidationStats();
    EXPECT_EQ(validation.OverflowCount, 0u);
    for (const ValidationVuidStat& entry : validation.Vuids)
        EXPECT_NE(entry.Vuid.find("SYNC-HAZARD"), 0u) << entry.Vuid << ": " << entry.FirstMessage;
    EXPECT_EQ(validation.ErrorCount, 0u);
}

// A cascade group's slices publish at cascadeIndexBase + c. Default base 0
// keeps the directional cascades at 0..3; a color fan-out (reflection probe
// faces) bases its slices in its own block so they never alias the view's
// own cascade-None slice or the shadow families.
TEST(RGGpuDriven, CascadeGroupPublishesRangesAtCascadeIndexBase)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto pipeline = GPUCullingFactory::CreateBalanced(dev.get());
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    constexpr uint8_t kFaceBase = 0x80u;
    pipeline->BeginFrame(&frame, scene.get());
    pipeline->SubmitView(MakeView(/*viewId=*/9, /*instances=*/8));
    CascadeCullingGroup cascades{};
    cascades.viewId = 9;
    cascades.cascadeCount = 2;
    cascades.instanceCount = 8;
    pipeline->SubmitCascadeGroup(cascades);
    CascadeCullingGroup faces{};
    faces.viewId = 9;
    faces.cascadeCount = 3;
    faces.cascadeIndexBase = kFaceBase;
    faces.shadowCasterDispatch = false;
    faces.instanceCount = 8;
    pipeline->SubmitCascadeGroup(faces);
    pipeline->EndFrame();

    std::vector<uint8_t> published;
    for (const auto& r : pipeline->GetViewVisibilityRanges())
        if (r.viewId == 9 && r.slicePhase == 0u)
            published.push_back(r.cascadeIndex);
    const std::vector<uint8_t> expected = {kCullingCascadeIndexNone, 0u, 1u,
                                           kFaceBase, kFaceBase + 1u, kFaceBase + 2u};
    EXPECT_EQ(published, expected)
        << "own slice, cascades at the default base, faces at their own base";

    frame.Execute();
    dev->WaitForIdle();
}

// The batch table a slice scatters from is its `table` field, not its cascade
// byte: a Color-table slice at a non-None cascade index (a probe face)
// publishes under the color key, and a Shadow-table slice publishes under the
// R1.5 shared-depth sentinel — with the SAME registry and depth-class span.
TEST(RGGpuDriven, SliceTableSelectsPublishedKeyIndependentOfCascadeIndex)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    BufferDesc vd;
    vd.size = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());
    RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
    const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

    BatchRegistry registry;
    registry.OnInstanceAdded(/*materialIndex=*/0u, /*meshIndex=*/0u, /*mirrored=*/false);
    // Material 0 is shared-depth eligible: a Shadow-table slice keys it on the
    // single-sided sentinel, a Color-table slice on the raw material.
    const uint8_t depthClass[1] = {static_cast<uint8_t>(MaterialDepthClass::EligibleSingleSided)};

    constexpr uint8_t kFaceIndex = 0x80u;
    builder->BeginArenaFrame();
    GPUDrawStreamBuilder::SliceRegistration face{};
    face.viewId                 = 1u;
    face.cascadeIndex           = kFaceIndex;
    face.table                  = GPUDrawStreamBuilder::SliceTable::Color;
    face.disableVisibilityCheck = true;
    builder->RegisterSlice(face);
    GPUDrawStreamBuilder::SliceRegistration cascade{};
    cascade.viewId                 = 1u;
    cascade.cascadeIndex           = 0u;
    cascade.table                  = GPUDrawStreamBuilder::SliceTable::Shadow;
    cascade.disableVisibilityCheck = true;
    builder->RegisterSlice(cascade);

    RGBuffer ordering = builder->ScheduleUnifiedScatter(
        frame, "Tables", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
        sceneRG.Meshes, registry, depthClass, /*materialColorClass=*/{},
        /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{}, 8u,
        static_cast<uint32_t>(scene->GetMeshes().size()));
    ASSERT_TRUE(ordering.IsValid());

    using Phase = GPUDrawStreamBuilder::SlicePhase;
    EXPECT_TRUE(builder->FindBatchDrawRange(1u, kFaceIndex, 0u, 0u, Phase::A).IsValid())
        << "a Color-table slice keys on the material whatever its cascade index";
    EXPECT_FALSE(builder->FindBatchDrawRange(
                     1u, kFaceIndex, GPUDrawStreamBuilder::kSharedDepthSingleSidedSentinel, 0u,
                     Phase::A).IsValid())
        << "a Color-table slice never publishes shadow sentinels";
    EXPECT_TRUE(builder->FindBatchDrawRange(
                    1u, 0u, GPUDrawStreamBuilder::kSharedDepthSingleSidedSentinel, 0u, Phase::A)
                    .IsValid())
        << "a Shadow-table slice keys eligible casters on the sentinel";
    EXPECT_FALSE(builder->FindBatchDrawRange(1u, 0u, 0u, 0u, Phase::A).IsValid())
        << "a Shadow-table slice does not publish the eligible material's raw key";

    frame.MarkOutput(ordering);
    frame.Execute();
    dev->WaitForIdle();
    dev->DestroyBuffer(visPhys);
}

// Two Color-table slices of ONE view, at distinct cascade indices, scattering
// in ONE call from DISJOINT visibility slices (the reflection-probe full-bake
// shape: six faces, one view, one scatter). Each slice must draw exactly its
// own visible instances — no leakage of the other slice's set, no double
// counting. Meshes carry power-of-two triangle counts so the per-slice
// triangle sum names the exact instance set that survived.
TEST(RGGpuDriven, ColorSlicesOfOneViewScatterTheirOwnVisibilitySets)
{
    GameEngine::Rendering::Tests::ScopedEnvVar statsEnv("GE_SCATTER_STATS", "1");

    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);

    auto scene = std::make_unique<GPUScene>(dev.get());
    ASSERT_TRUE(scene->Initialize(256u, 32u));
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;
    if (!builder->IsScatterStatsActive())
        GTEST_SKIP() << "stats scatter variant unavailable";

    constexpr uint32_t kInstances = 4u;
    // Triangle counts 1/2/4/8: a slice's drawnTriangles is the bitmask of the
    // instances it drew.
    for (uint32_t i = 0; i < kInstances; ++i)
    {
        GPUMesh m{};
        m.indexCount        = 3u * (1u << i);
        m.vertexCount       = 3u;
        m.lodCount          = 1u;
        m.boundingRadius    = 1.0f;
        m.lodIndexCount[0]  = m.indexCount;
        m.lodIndexOffset[0] = 0u;
        m.lodThreshold[0]   = 0.0f;
        const uint32_t mesh = scene->AddMesh(m);
        GPUInstance inst{};
        inst.materialIndex  = 0u;
        inst.meshIndex      = mesh;
        inst.boundingRadius = 1.0f;
        scene->AddInstance(inst);
    }
    scene->FlushGPUBuffers();

    // Two disjoint visibility slices in one buffer, laid out exactly as
    // GPUCullingPipeline lays out a fused group's slices.
    const size_t alignBytes =
        std::max<size_t>(dev->GetCapabilities().minStorageBufferOffsetAlignment, sizeof(uint32_t));
    const uint32_t sliceAOffsetBytes = 0u;
    const uint32_t sliceBOffsetBytes = static_cast<uint32_t>(alignBytes);
    BufferDesc vd;
    vd.size        = sliceBOffsetBytes + kInstances * sizeof(uint32_t);
    vd.usage       = static_cast<uint32_t>(BufferUsage::Storage);
    vd.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());
    {
        std::vector<uint32_t> bits(vd.size / sizeof(uint32_t), 0u);
        const uint32_t aBase = sliceAOffsetBytes / sizeof(uint32_t);
        const uint32_t bBase = sliceBOffsetBytes / sizeof(uint32_t);
        bits[aBase + 0] = 1u; // slice A sees instances 0,1 -> 1 + 2 = 3 triangles
        bits[aBase + 1] = 1u;
        bits[bBase + 2] = 1u; // slice B sees instances 2,3 -> 4 + 8 = 12 triangles
        bits[bBase + 3] = 1u;
        dev->UpdateBuffer(visPhys, 0, vd.size, bits.data());
    }

    constexpr uint32_t kViewId   = 1u;
    constexpr uint8_t  kFaceOne  = 0x80u;
    constexpr uint8_t  kFaceTwo  = 0x81u;

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

    auto runFrame = [&](uint64_t frameIndex)
    {
        builder->BeginArenaFrame();
        scene->FlushGPUBuffers();
        frame.BeginFrame(frameIndex);
        RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
        const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

        for (const uint8_t face : {kFaceOne, kFaceTwo})
        {
            GPUDrawStreamBuilder::SliceRegistration s{};
            s.viewId                = kViewId;
            s.cascadeIndex          = face;
            s.table                 = GPUDrawStreamBuilder::SliceTable::Color;
            s.visibilityOffsetBytes = face == kFaceOne ? sliceAOffsetBytes : sliceBOffsetBytes;
            builder->RegisterSlice(s);
        }

        RGBuffer ordering = builder->ScheduleUnifiedScatter(
            frame, "ProbeFaces", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
            sceneRG.Meshes, scene->GetBatchRegistry(), /*materialDepthClass=*/{},
            /*materialColorClass=*/{}, /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{}, kInstances,
            static_cast<uint32_t>(scene->GetMeshes().size()));
        EXPECT_TRUE(ordering.IsValid());
        frame.MarkOutput(ordering);
        frame.Execute();
        builder->OnFrameSubmitted(frame, frame.SubmissionToken());
        dev->WaitForIdle();
    };

    runFrame(0);
    runFrame(1); // the reduce in this BeginArenaFrame publishes frame 0's stats

    // Each slice publishes its own range per (material, mesh), and the two
    // slices' record regions must not alias.
    using Phase = GPUDrawStreamBuilder::SlicePhase;
    for (uint32_t mesh = 0; mesh < kInstances; ++mesh)
    {
        const auto ra = builder->FindBatchDrawRange(kViewId, kFaceOne, 0u, mesh, Phase::A);
        const auto rb = builder->FindBatchDrawRange(kViewId, kFaceTwo, 0u, mesh, Phase::A);
        ASSERT_TRUE(ra.IsValid() && rb.IsValid()) << "mesh " << mesh;
        EXPECT_NE(ra.even.cmdByteOffset, rb.even.cmdByteOffset)
            << "mesh " << mesh << ": slices must own disjoint record regions";
        EXPECT_NE(ra.even.countByteOffset, rb.even.countByteOffset)
            << "mesh " << mesh << ": slices must own disjoint count slots";
    }

    struct Sample
    {
        uint32_t passedCasters  = 0;
        uint64_t drawnTriangles = 0;
        bool     present        = false;
    };
    auto sampleOf = [&](uint8_t face)
    {
        Sample out{};
        for (const auto& s : builder->GetShadowArcStats())
            if (s.viewId == kViewId && s.cascadeIndex == face && s.phase == 0u)
            {
                out.passedCasters  = s.passedCasters;
                out.drawnTriangles = s.drawnTriangles;
                out.present        = true;
            }
        return out;
    };
    // The reduce runs in BeginArenaFrame, so frame 1's counters land here.
    builder->BeginArenaFrame();
    const Sample a = sampleOf(kFaceOne);
    const Sample b = sampleOf(kFaceTwo);
    ASSERT_TRUE(a.present && b.present) << "per-slice stats missing — instrument broken";

    EXPECT_EQ(a.passedCasters, 2u) << "slice A must emit one record per instance it sees";
    EXPECT_EQ(b.passedCasters, 2u) << "slice B must emit one record per instance it sees";
    EXPECT_EQ(a.drawnTriangles, 3u) << "slice A must draw instances {0,1} only";
    EXPECT_EQ(b.drawnTriangles, 12u) << "slice B must draw instances {2,3} only";

    dev->DestroyBuffer(visPhys);
}

// Crossfade head/tail publication. Two properties the depth prepass depends on:
// the tail is a segment of its own that the depth consumer can decline to issue,
// and turning the feature on does NOT move the head region — same arena base,
// same byte offset, so the prepass draws exactly the records it drew before.
// A layout that folded the tail into the row (the pre-split shape) fails the
// second half: every row after the first shifts.
//
// Nothing fades in this fixture, so the enabled arm is also the AT-REST shape:
// publication keys on the duration, never on live fades. That is what puts the
// tail variant's compile request on the first enabled frame, and equally what
// makes the at-rest residual one count-0 indirect draw per present tail.
TEST(RGGpuDriven, CrossfadeTailIsASeparateSegmentAndLeavesTheHeadRegionInPlace)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;

    FramePools pools(dev.get());
    BufferDesc vd;
    vd.size = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());

    // Two rows, so a shifted record-offset prefix shows up as a moved second
    // row rather than only a moved block base. THREE instances per row,
    // deliberately odd: a tail region holds PAIRS, so its bound must round down
    // to whole pairs — a row of capacity 3 publishes a tail bound of 2.
    BatchRegistry registry;
    for (uint32_t mesh = 0; mesh < 2u; ++mesh)
        for (uint32_t i = 0; i < 3u; ++i)
            registry.OnInstanceAdded(/*materialIndex=*/0u, mesh, /*mirrored=*/false);

    // A camera slice crossfades only with a real perspective term and no forced
    // level — the same gate the scheduler applies.
    GPUDrawStreamBuilder::SliceRegistration slice{};
    slice.viewId                 = 1u;
    slice.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
    slice.disableVisibilityCheck = true;
    slice.lod.projection.ScaleY  = 1.0f;

    auto scheduleOnce = [&](float crossfadeDuration)
    {
        RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);
        RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
        const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

        builder->BeginArenaFrame();
        GPUDrawStreamBuilder::SliceRegistration s2 = slice;
        s2.lod.crossfadeDuration = crossfadeDuration;
        builder->RegisterSlice(s2);
        RGBuffer ordering = builder->ScheduleUnifiedScatter(
            frame, "XF", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
            sceneRG.Meshes, registry, /*materialDepthClass=*/{}, /*materialColorClass=*/{},
            /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{}, 8u,
            static_cast<uint32_t>(scene->GetMeshes().size()));
        EXPECT_TRUE(ordering.IsValid());
        std::array<GPUDrawStreamBuilder::BatchDrawRange, 2> out{};
        for (uint32_t mesh = 0; mesh < 2u; ++mesh)
            out[mesh] = builder->FindBatchDrawRange(
                1u, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, mesh,
                GPUDrawStreamBuilder::SlicePhase::A);
        frame.MarkOutput(ordering);
        frame.Execute();
        dev->WaitForIdle();
        return out;
    };

    const auto off = scheduleOnce(0.0f);
    const auto on  = scheduleOnce(0.25f);

    for (uint32_t mesh = 0; mesh < 2u; ++mesh)
    {
        ASSERT_TRUE(off[mesh].IsValid()) << "mesh " << mesh;
        ASSERT_TRUE(on[mesh].IsValid()) << "mesh " << mesh;

        EXPECT_FALSE(off[mesh].evenTail.IsPresent())
            << "mesh " << mesh << ": with the feature off the tail segment must be ABSENT, "
               "so consumers issue exactly the draws they issued before it existed";

        EXPECT_TRUE(on[mesh].evenTail.IsPresent()) << "mesh " << mesh;
        EXPECT_EQ(on[mesh].even.maxDrawCount, 3u) << "mesh " << mesh;
        EXPECT_EQ(on[mesh].evenTail.maxDrawCount, 2u)
            << "mesh " << mesh << ": the tail bound must round the odd capacity down to a "
               "whole pair, or the consumer draws a slot the scatter refused to write";
        EXPECT_NE(on[mesh].evenTail.cmdByteOffset, on[mesh].even.cmdByteOffset)
            << "mesh " << mesh << ": the tail must live in its own record block";
        EXPECT_NE(on[mesh].evenTail.countByteOffset, on[mesh].even.countByteOffset)
            << "mesh " << mesh << ": the tail must have its own cursor";

        // The load-bearing one: the head region does not move.
        EXPECT_EQ(on[mesh].even.cmdByteOffset, off[mesh].even.cmdByteOffset)
            << "mesh " << mesh << ": enabling the crossfade moved the HEAD record region";
        EXPECT_EQ(on[mesh].even.countByteOffset, off[mesh].even.countByteOffset)
            << "mesh " << mesh << ": enabling the crossfade moved the HEAD cursor";
        EXPECT_EQ(on[mesh].even.maxDrawCount, off[mesh].even.maxDrawCount)
            << "mesh " << mesh << ": capacity is the snapshot live count either way";

        // The consumer-rule API against the REAL published range: one segment
        // set, head then tail, issued by the depth prepass and the colour pass
        // alike. Their equality is what makes early-Z admit exactly the
        // fragments the colour dither keeps.
        const auto segs = on[mesh].Segments();
        ASSERT_EQ(segs.count, 2u) << "mesh " << mesh;
        EXPECT_EQ(segs.items[0].segment.cmdByteOffset, on[mesh].even.cmdByteOffset)
            << "mesh " << mesh;
        EXPECT_FALSE(segs.items[0].crossfading) << "mesh " << mesh;
        EXPECT_EQ(segs.items[1].segment.cmdByteOffset, on[mesh].evenTail.cmdByteOffset)
            << "mesh " << mesh << ": both passes issue the tail";
        EXPECT_TRUE(segs.items[1].crossfading) << "mesh " << mesh;
    }

    dev->DestroyBuffer(visPhys);
}

// The consumer rule as API, all parities: Segments() yields heads AND crossfade
// tails, with the parity each segment draws under and `crossfading` set on the
// tails alone. There is ONE accessor because the depth prepass and the colour
// pass must issue the SAME set — a tail drawn in only one of them is exactly the
// asymmetry that either z-kills the dither or leaves the fading instance out of
// prepass depth. Pure struct; no device.
TEST(RGGpuDriven, SegmentsYieldHeadsAndTailsPerParityForEveryRasterPass)
{
    GPUDrawStreamBuilder::BatchDrawRange range{};
    range.even         = {/*cmd=*/100u, /*count=*/10u, /*max=*/3u};
    range.evenTail     = {/*cmd=*/200u, /*count=*/20u, /*max=*/2u};
    range.mirrored     = {/*cmd=*/300u, /*count=*/30u, /*max=*/3u};
    range.mirroredTail = {/*cmd=*/400u, /*count=*/40u, /*max=*/2u};

    const auto segs = range.Segments();
    ASSERT_EQ(segs.count, 4u);
    EXPECT_EQ(segs.items[0].segment.cmdByteOffset, 100u);
    EXPECT_FALSE(segs.items[0].mirrored);
    EXPECT_FALSE(segs.items[0].crossfading) << "the parity-0 HEAD must not take the dither variant";
    EXPECT_EQ(segs.items[1].segment.cmdByteOffset, 200u);
    EXPECT_FALSE(segs.items[1].mirrored);
    EXPECT_TRUE(segs.items[1].crossfading) << "the parity-0 TAIL must take the dither variant";
    EXPECT_EQ(segs.items[2].segment.cmdByteOffset, 300u);
    EXPECT_TRUE(segs.items[2].mirrored);
    EXPECT_FALSE(segs.items[2].crossfading) << "the parity-1 HEAD must not take the dither variant";
    EXPECT_EQ(segs.items[3].segment.cmdByteOffset, 400u);
    EXPECT_TRUE(segs.items[3].mirrored);
    EXPECT_TRUE(segs.items[3].crossfading) << "the parity-1 TAIL must take the dither variant";

    // An all-mirrored batch (only the parity-1 row exists): the absent parity-0
    // segments are skipped and the flip flag survives.
    GPUDrawStreamBuilder::BatchDrawRange mirroredOnly{};
    mirroredOnly.mirrored     = {/*cmd=*/300u, /*count=*/30u, /*max=*/3u};
    mirroredOnly.mirroredTail = {/*cmd=*/400u, /*count=*/40u, /*max=*/2u};
    const auto segsM = mirroredOnly.Segments();
    ASSERT_EQ(segsM.count, 2u);
    EXPECT_EQ(segsM.items[0].segment.cmdByteOffset, 300u);
    EXPECT_TRUE(segsM.items[0].mirrored);
    EXPECT_FALSE(segsM.items[0].crossfading);
    EXPECT_EQ(segsM.items[1].segment.cmdByteOffset, 400u);
    EXPECT_TRUE(segsM.items[1].mirrored);
    EXPECT_TRUE(segsM.items[1].crossfading);
}

// A tail-less range is BOTH the feature-OFF shape and the shape every shadow /
// cascade slice publishes (only a cascade=None slice reserves a tail block).
// There, no consumer may ask for the dither variant at all — that is what makes
// the default byte-identical and what keeps a dithered caster, whose holes PCF
// would average into a washed-out shadow, structurally impossible.
TEST(RGGpuDriven, ATailLessRangeAsksNoPassForTheDitherVariant)
{
    GPUDrawStreamBuilder::BatchDrawRange tailLess{};
    tailLess.even     = {/*cmd=*/100u, /*count=*/10u, /*max=*/3u};
    tailLess.mirrored = {/*cmd=*/300u, /*count=*/30u, /*max=*/3u};

    const auto segs = tailLess.Segments();
    ASSERT_EQ(segs.count, 2u);
    EXPECT_EQ(segs.items[0].segment.cmdByteOffset, 100u);
    EXPECT_EQ(segs.items[1].segment.cmdByteOffset, 300u);
    for (const auto& sd : segs)
        EXPECT_FALSE(sd.crossfading)
            << "a tail-less range asked a raster pass for the dither variant";
}

// A kept cascade draws one caster class per parity, as heads. Segments() stays the draw list of
// every other pass and never yields a class segment.
TEST(RGGpuDriven, ClassSegmentsYieldTheRecordsOfOneCasterClassPerParity)
{
    using CasterClass = GPUDrawStreamBuilder::CasterClass;
    GPUDrawStreamBuilder::BatchDrawRange range{};
    range.even            = {/*cmd=*/100u, /*count=*/10u, /*max=*/3u};
    range.mirrored        = {/*cmd=*/300u, /*count=*/30u, /*max=*/3u};
    range.evenStatic      = {/*cmd=*/500u, /*count=*/50u, /*max=*/3u};
    range.evenDynamic     = {/*cmd=*/600u, /*count=*/60u, /*max=*/3u};
    range.mirroredStatic  = {/*cmd=*/700u, /*count=*/70u, /*max=*/3u};
    range.mirroredDynamic = {/*cmd=*/800u, /*count=*/80u, /*max=*/3u};

    const auto heads = range.Segments();
    ASSERT_EQ(heads.count, 2u);
    EXPECT_EQ(heads.items[0].segment.cmdByteOffset, 100u);
    EXPECT_EQ(heads.items[1].segment.cmdByteOffset, 300u);

    const auto statics = range.ClassSegments(CasterClass::Static);
    ASSERT_EQ(statics.count, 2u);
    EXPECT_EQ(statics.items[0].segment.cmdByteOffset, 500u);
    EXPECT_FALSE(statics.items[0].mirrored);
    EXPECT_EQ(statics.items[1].segment.cmdByteOffset, 700u);
    EXPECT_TRUE(statics.items[1].mirrored);
    const auto dynamics = range.ClassSegments(CasterClass::Dynamic);
    ASSERT_EQ(dynamics.count, 2u);
    EXPECT_EQ(dynamics.items[0].segment.cmdByteOffset, 600u);
    EXPECT_FALSE(dynamics.items[0].mirrored);
    EXPECT_EQ(dynamics.items[1].segment.cmdByteOffset, 800u);
    EXPECT_TRUE(dynamics.items[1].mirrored);
    for (const auto& sd : statics)
        EXPECT_FALSE(sd.crossfading);
    for (const auto& sd : dynamics)
        EXPECT_FALSE(sd.crossfading);

    GPUDrawStreamBuilder::BatchDrawRange unsplit{};
    unsplit.even = {/*cmd=*/100u, /*count=*/10u, /*max=*/3u};
    EXPECT_EQ(unsplit.ClassSegments(CasterClass::Static).count, 0u);
}

// The split through the real schedule, with and without consolidation: the heads of a split cascade
// slice keep the offsets and bounds of the unsplit one, and each class has its own records and cursor.
TEST(RGGpuDriven, ASplitCascadeSlicePublishesClassSegmentsBesideUnchangedHeads)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;
    ASSERT_TRUE(PackagesLoad({kGroupCompactPackage}));
    if (!builder->GetOrCreateGroupCompactPipeline().IsValid())
        GTEST_SKIP() << kGroupCompactPipelineNotCreated;

    FramePools pools(dev.get());
    BufferDesc vd;
    vd.size = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());

    BatchRegistry registry;
    for (uint32_t mesh = 0; mesh < 2u; ++mesh)
        for (uint32_t i = 0; i < 3u; ++i)
            registry.OnInstanceAdded(/*materialIndex=*/0u, mesh, /*mirrored=*/false);
    const uint8_t depthClass[1] = {static_cast<uint8_t>(MaterialDepthClass::EligibleSingleSided)};
    const std::vector<uint32_t> meshOrdered{0u, 1u};
    const std::vector<uint32_t> orderedToGroup{3u, 3u};
    constexpr uint8_t kCascade = 3u;
    constexpr uint32_t kSentinel = GPUDrawStreamBuilder::kSharedDepthSingleSidedSentinel;

    auto scheduleOnce = [&](bool split, bool grouped)
    {
        RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);
        RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
        const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

        builder->BeginArenaFrame();
        GPUDrawStreamBuilder::SliceRegistration slice{};
        slice.viewId                 = 1u;
        slice.cascadeIndex           = kCascade;
        slice.table                  = GPUDrawStreamBuilder::SliceTable::Shadow;
        slice.disableVisibilityCheck = true;
        slice.splitsCasterClasses    = split;
        builder->RegisterSlice(slice);
        const std::vector<uint32_t> noOrder;
        RGBuffer ordering = builder->ScheduleUnifiedScatter(
            frame, "Split", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
            sceneRG.Meshes, registry, depthClass, /*materialColorClass=*/{},
            grouped ? meshOrdered : noOrder, grouped ? orderedToGroup : noOrder, 8u,
            static_cast<uint32_t>(scene->GetMeshes().size()));
        EXPECT_TRUE(ordering.IsValid());
        std::vector<GPUDrawStreamBuilder::BatchDrawRange> out;
        for (const uint32_t key : grouped ? std::vector<uint32_t>{3u} : std::vector<uint32_t>{0u, 1u})
            out.push_back(builder->FindBatchDrawRange(1u, kCascade, kSentinel, key,
                                                      GPUDrawStreamBuilder::SlicePhase::A));
        frame.MarkOutput(ordering);
        frame.Execute();
        dev->WaitForIdle();
        return out;
    };

    using CasterClass = GPUDrawStreamBuilder::CasterClass;
    for (const bool grouped : {false, true})
    {
        const auto off = scheduleOnce(/*split=*/false, grouped);
        const auto on  = scheduleOnce(/*split=*/true, grouped);
        ASSERT_EQ(on.size(), off.size());
        for (size_t r = 0; r < on.size(); ++r)
        {
            SCOPED_TRACE(testing::Message() << "grouped " << grouped << " range " << r);
            ASSERT_TRUE(off[r].IsValid());
            ASSERT_TRUE(on[r].IsValid());
            const auto offHeads = off[r].Segments();
            const auto onHeads  = on[r].Segments();
            ASSERT_EQ(onHeads.count, offHeads.count);
            for (uint32_t i = 0; i < onHeads.count; ++i)
            {
                EXPECT_EQ(onHeads.items[i].segment.cmdByteOffset, offHeads.items[i].segment.cmdByteOffset);
                EXPECT_EQ(onHeads.items[i].segment.countByteOffset, offHeads.items[i].segment.countByteOffset);
                EXPECT_EQ(onHeads.items[i].segment.maxDrawCount, offHeads.items[i].segment.maxDrawCount);
                EXPECT_EQ(onHeads.items[i].mirrored, offHeads.items[i].mirrored);
            }
            EXPECT_EQ(off[r].ClassSegments(CasterClass::Static).count, 0u);
            EXPECT_EQ(off[r].ClassSegments(CasterClass::Dynamic).count, 0u);

            const auto statics  = on[r].ClassSegments(CasterClass::Static);
            const auto dynamics = on[r].ClassSegments(CasterClass::Dynamic);
            ASSERT_EQ(statics.count, 1u);
            ASSERT_EQ(dynamics.count, 1u);
            const auto& head = on[r].even;
            for (const auto* cls : {&statics.items[0].segment, &dynamics.items[0].segment})
            {
                EXPECT_EQ(cls->maxDrawCount, head.maxDrawCount) << "a class block holds a whole row";
                EXPECT_NE(cls->cmdByteOffset, head.cmdByteOffset) << "a class has its own records";
                EXPECT_NE(cls->countByteOffset, head.countByteOffset) << "a class has its own cursor";
            }
            EXPECT_NE(statics.items[0].segment.cmdByteOffset, dynamics.items[0].segment.cmdByteOffset);
            EXPECT_NE(statics.items[0].segment.countByteOffset, dynamics.items[0].segment.countByteOffset);
        }
    }

    dev->DestroyBuffer(visPhys);
}

// P2 — the shared cascade=None slice: with a non-empty color-class map, the
// color/depth-prepass slice publishes ONE range per (colorClassId, mesh). The
// color pass AND the depth prepass both look up by colorClassId, so they
// resolve the SAME merged range by construction — a shared-slice desync
// (color-only A/B misses it) cannot happen. A stale lookup by a
// merged member's raw materialIndex must find NOTHING, proving the re-key is
// mandatory and lockstep across both consumers.
TEST(RGGpuDriven, ColorClassMergePublishesOneSharedRangePerClass)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    BufferDesc vd;
    vd.size = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());
    RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
    const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

    // mat 0 and mat 1 on mesh 0 share color class C0; the map merges them.
    BatchRegistry registry;
    registry.OnInstanceAdded(/*materialIndex=*/0u, /*meshIndex=*/0u, /*mirrored=*/false);
    registry.OnInstanceAdded(/*materialIndex=*/1u, /*meshIndex=*/0u, /*mirrored=*/false);
    const uint32_t C0 = GPUDrawStreamBuilder::kColorClassBase;
    const std::vector<uint32_t> colorClass{C0, C0};

    builder->BeginArenaFrame();
    GPUDrawStreamBuilder::SliceRegistration slice{};
    slice.viewId                 = 1u;
    slice.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
    slice.disableVisibilityCheck = true;
    builder->RegisterSlice(slice);

    RGBuffer ordering = builder->ScheduleUnifiedScatter(
        frame, "ColorMerge", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres, sceneRG.Meshes, registry,
        /*materialDepthClass=*/{}, colorClass, /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{}, 8u,
        static_cast<uint32_t>(scene->GetMeshes().size()));
    ASSERT_TRUE(ordering.IsValid());

    // One published range keyed on the CLASS id: both the color pass and the
    // main-view depth prepass look this up by colorClassId, so they land on the
    // identical merged range. maxDrawCount == the merged capacity (mat0 + mat1).
    const auto merged = builder->FindBatchDrawRange(
        1u, GPUDrawStreamBuilder::kCascadeIndexNone, C0, 0u,
        GPUDrawStreamBuilder::SlicePhase::A);
    ASSERT_TRUE(merged.IsValid());
    EXPECT_EQ(merged.even.maxDrawCount, 2u) << "merged range must bound both members' instances";

    // A lookup by a merged member's raw materialIndex (the pre-P2 key) must miss
    // — the table is keyed by the class id, so a non-lockstep consumer would
    // silently draw nothing rather than double-draw.
    EXPECT_FALSE(builder->FindBatchDrawRange(1u, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 0u,
                                             GPUDrawStreamBuilder::SlicePhase::A)
                     .IsValid());
    EXPECT_FALSE(builder->FindBatchDrawRange(1u, GPUDrawStreamBuilder::kCascadeIndexNone, 1u, 0u,
                                             GPUDrawStreamBuilder::SlicePhase::A)
                     .IsValid());

    frame.MarkOutput(ordering);
    frame.Execute();
    dev->WaitForIdle();

    dev->DestroyBuffer(visPhys);
}

// Draw consolidation: non-empty ordered/group spans make the schedule build
// ordered-axis tables and publish ONE range per (classKey, group) RUN keyed by
// pool-group id — one DrawIndexedIndirectCount per (classKey, group) instead
// of per (classKey, mesh), spanning the run's mesh-major-compacted draw block.
// Consumers look up by group on the same signal; a non-lockstep per-mesh
// lookup for a mesh whose id differs from its group must find nothing
// (draw-nothing, never double-draw — the P2 re-key precedent).
TEST(RGGpuDriven, GroupedSchedulePublishesOneRangePerPoolGroup)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;
    ASSERT_TRUE(PackagesLoad({kGroupCompactPackage}));
    if (!builder->GetOrCreateGroupCompactPipeline().IsValid())
        GTEST_SKIP() << kGroupCompactPipelineNotCreated;

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    BufferDesc vd;
    vd.size = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());
    RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
    const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

    // Three meshes of material 0 share pool group 3.
    BatchRegistry registry;
    registry.OnInstanceAdded(0u, 0u, /*mirrored=*/false);
    registry.OnInstanceAdded(0u, 1u, /*mirrored=*/false);
    // Mirrored capacities 3, 1 and 2 hold one pair, none and one pair.
    // The run must count both pairs even though neither row can hold four draws.
    for (uint32_t i = 0; i < 3u; ++i)
        registry.OnInstanceAdded(0u, 0u, /*mirrored=*/true);
    registry.OnInstanceAdded(0u, 1u, /*mirrored=*/true);
    registry.OnInstanceAdded(0u, 2u, /*mirrored=*/true);
    registry.OnInstanceAdded(0u, 2u, /*mirrored=*/true);
    const std::vector<uint32_t> meshOrdered{0u, 1u, 2u};
    const std::vector<uint32_t> orderedToGroup{3u, 3u, 3u};

    builder->BeginArenaFrame();
    GPUDrawStreamBuilder::SliceRegistration slice{};
    slice.viewId                 = 1u;
    slice.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
    slice.disableVisibilityCheck = true;
    slice.lod.projection.ScaleY  = 1.0f;
    slice.lod.crossfadeDuration  = 0.25f;
    builder->RegisterSlice(slice);

    RGBuffer ordering = builder->ScheduleUnifiedScatter(
        frame, "Grouped", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
        sceneRG.Meshes, registry,
        /*materialDepthClass=*/{}, /*materialColorClass=*/{}, meshOrdered, orderedToGroup, 8u,
        static_cast<uint32_t>(scene->GetMeshes().size()));
    ASSERT_TRUE(ordering.IsValid());

    // One merged range under (mat 0, group 3), bounding all three meshes.
    const auto merged = builder->FindBatchDrawRange(
        1u, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 3u,
        GPUDrawStreamBuilder::SlicePhase::A);
    ASSERT_TRUE(merged.IsValid());
    EXPECT_EQ(merged.even.maxDrawCount, 2u);
    EXPECT_EQ(merged.mirrored.maxDrawCount, 6u);
    EXPECT_EQ(merged.evenTail.maxDrawCount, 0u) << "two singletons cannot share a crossfade pair";
    EXPECT_EQ(merged.mirroredTail.maxDrawCount, 4u);
    EXPECT_EQ(merged.Segments().count, 3u);

    // Only the group key remains. A stale mesh lookup must not consume the group twice.
    for (const uint32_t mesh : meshOrdered)
    {
        EXPECT_FALSE(builder->FindBatchDrawRange(1u, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, mesh,
                                                 GPUDrawStreamBuilder::SlicePhase::A)
                         .IsValid());
    }

    frame.MarkOutput(ordering);
    frame.Execute();
    dev->WaitForIdle();

    dev->DestroyBuffer(visPhys);
}

// Winding parity: MakeStreamKey masks the mesh field to 24 bits, so a batch's
// parity-0 and parity-1 table rows collapse to the SAME range-map key. The
// publish step MUST merge them into ONE BatchDrawRange with two segments (even
// + mirrored) rather than overwrite (must-fix #3). A mirror-free batch keeps a
// single-segment range (byte-identical to pre-parity).
TEST(RGGpuDriven, ScheduleUnifiedScatterMergesParitySiblingsIntoTwoSegments)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);

    BufferDesc vd;
    vd.size = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());
    RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
    const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

    // (mat 0, mesh 0): 2 non-mirrored + 3 mirrored — one batch, both parities.
    // (mat 1, mesh 0): 1 non-mirrored only — a mirror-free single-segment batch.
    BatchRegistry registry;
    registry.OnInstanceAdded(0u, 0u, /*mirrored=*/false);
    registry.OnInstanceAdded(0u, 0u, /*mirrored=*/false);
    registry.OnInstanceAdded(0u, 0u, /*mirrored=*/true);
    registry.OnInstanceAdded(0u, 0u, /*mirrored=*/true);
    registry.OnInstanceAdded(0u, 0u, /*mirrored=*/true);
    registry.OnInstanceAdded(1u, 0u, /*mirrored=*/false);

    builder->BeginArenaFrame();
    GPUDrawStreamBuilder::SliceRegistration slice{};
    slice.viewId                 = 1u;
    slice.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
    slice.disableVisibilityCheck = true;
    builder->RegisterSlice(slice);

    RGBuffer ordering = builder->ScheduleUnifiedScatter(
        frame, "Parity", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres, sceneRG.Meshes, registry,
        /*materialDepthClass=*/{}, /*materialColorClass=*/{}, /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{}, 8u,
        static_cast<uint32_t>(scene->GetMeshes().size()));
    ASSERT_TRUE(ordering.IsValid());

    // (mat 0, mesh 0): ONE range with both segments, disjoint offsets, capacities split.
    const auto mixed = builder->FindBatchDrawRange(
        1u, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 0u, GPUDrawStreamBuilder::SlicePhase::A);
    ASSERT_TRUE(mixed.IsValid());
    EXPECT_TRUE(mixed.even.IsPresent());
    EXPECT_TRUE(mixed.mirrored.IsPresent());
    EXPECT_EQ(mixed.even.maxDrawCount, 2u);         // even (non-mirrored)
    EXPECT_EQ(mixed.mirrored.maxDrawCount, 3u); // odd (mirrored)
    EXPECT_NE(mixed.even.cmdByteOffset, mixed.mirrored.cmdByteOffset)
        << "the mirrored segment must NOT overwrite the even segment (must-fix #3)";
    EXPECT_NE(mixed.even.countByteOffset, mixed.mirrored.countByteOffset);

    // (mat 1, mesh 0): mirror-free → single even segment, no mirrored sibling.
    const auto pure = builder->FindBatchDrawRange(
        1u, GPUDrawStreamBuilder::kCascadeIndexNone, 1u, 0u, GPUDrawStreamBuilder::SlicePhase::A);
    ASSERT_TRUE(pure.IsValid());
    EXPECT_TRUE(pure.even.IsPresent());
    EXPECT_FALSE(pure.mirrored.IsPresent()) << "a mirror-free batch keeps a single-segment range";
    EXPECT_EQ(pure.even.maxDrawCount, 1u);

    frame.MarkOutput(ordering);
    frame.Execute();
    dev->WaitForIdle();

    dev->DestroyBuffer(visPhys);
}

// P3 recycle reset — a recycled GPUScene slot must not hand the prior tenant's
// dwell-band history to its new tenant. The band rule is idempotent, so an
// inherited level inside the band is a PERMANENT fixed point at a still camera
// (in BatchScatterComputeTests, ConservativeBoundsPreserveReferenceHysteresis holds
// a previous level the stateless pick would drop, and
// LodBandConvergesToAFixedPointInOneStep shows the held level does not move again);
// the only exit is the OnInstanceSlotsRecycled → EnsurePrevLodBuffer sentinel
// refill, driven here end-to-end through ScheduleUnifiedScatter + a real Execute
// per app frame. Instrument: the per-slice drawnTriangles stats channel (a LEVEL
// readout — the two meshes' distinct per-level triangle counts make the slice sum
// identify WHICH slot a refill touched, so a wrong-slot or whole-buffer fill cannot
// alias the pass).
namespace
{
using GameEngine::Rendering::Tests::ScopedEnvVar;
} // namespace

TEST(RGGpuDriven, RecycledSlotDwellHistoryResetsToTheStatelessPick)
{
    // The stats scatter variant compiles in drawnTriangles/lodChanges; the env
    // request is latched at this builder's first pipeline build.
    ScopedEnvVar statsEnv("GE_SCATTER_STATS", "1");

    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);

    auto scene = std::make_unique<GPUScene>(dev.get());
    ASSERT_TRUE(scene->Initialize(256u, 32u));
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;
    if (!builder->IsScatterStatsActive())
        GTEST_SKIP() << "stats scatter variant unavailable";

    // Two 2-level meshes with DISTINCT per-level triangle counts and one switch
    // threshold at coverage 0.1 (radius 1, projScaleY 1 => coverage = 1/dist).
    auto makeMesh = [](uint32_t lod0Indices, uint32_t lod1Indices)
    {
        GPUMesh m{};
        m.indexCount        = lod0Indices;
        m.vertexCount       = 3u;
        m.lodCount          = 2u;
        m.boundingRadius    = 1.0f;
        m.lodIndexCount[0]  = lod0Indices;
        m.lodIndexOffset[0] = 0u;
        m.lodIndexCount[1]  = lod1Indices;
        m.lodIndexOffset[1] = lod0Indices;
        m.lodThreshold[0]   = 0.1f;
        m.lodThreshold[1]   = 0.0f; // coarsest level always clears
        return m;
    };
    const uint32_t meshA = scene->AddMesh(makeMesh(30u, 12u)); // LOD0 10 tri / LOD1 4 tri
    const uint32_t meshB = scene->AddMesh(makeMesh(60u, 6u));  // LOD0 20 tri / LOD1 2 tri

    auto makeInstance = [](uint32_t materialIndex, uint32_t meshIndex)
    {
        GPUInstance inst{};
        inst.materialIndex  = materialIndex;
        inst.meshIndex      = meshIndex;
        inst.boundingRadius = 1.0f;
        return inst;
    };
    scene->AddInstance(makeInstance(1u, meshA)); // slot 0
    scene->AddInstance(makeInstance(2u, meshB)); // slot 1 — recycled below
    scene->AddInstance(makeInstance(1u, meshA)); // slot 2

    constexpr uint32_t kViewId    = 1u;
    constexpr float    kBand      = 0.25f;
    constexpr float    kFarDist   = 11.0f; // coverage 0.0909 < 0.1: coarse everywhere
    constexpr float    kStillDist = 9.0f;  // coverage 0.1111: the stateless pick is
                                           // LOD0, the banded gain gate (0.125) holds
    // Camera-slice triangle sums (slots A + B + A):
    constexpr uint64_t kAllHeldCoarse = 4u + 2u + 4u;  // every slot held at LOD1
    constexpr uint64_t kSlot1Reset    = 4u + 20u + 4u; // ONLY slot 1 re-picked LOD0

    BufferDesc vd;
    vd.size  = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

    // One app frame at `dist` (a still camera = the same dist every call).
    // Returns the PREVIOUS frame's camera-slice stats, reduced by this frame's
    // BeginArenaFrame (fence-gated; complete by the prior WaitForIdle).
    struct SliceSample
    {
        uint64_t drawnTriangles = 0;
        uint32_t lodChanges     = 0;
        bool     present        = false;
    };
    uint64_t frameIndex = 0;
    auto runFrame = [&](float dist, std::vector<uint32_t> recycled)
    {
        builder->BeginArenaFrame();
        SliceSample prev{};
        for (const auto& s : builder->GetShadowArcStats())
            if (s.viewId == kViewId && s.cascadeIndex == GPUDrawStreamBuilder::kCascadeIndexNone)
            {
                prev.drawnTriangles = s.drawnTriangles;
                prev.lodChanges     = s.lodChanges;
                prev.present        = true;
            }
        if (!recycled.empty())
            builder->OnInstanceSlotsRecycled(std::move(recycled));

        scene->FlushGPUBuffers();
        frame.BeginFrame(frameIndex++);
        RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
        const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

        GPUDrawStreamBuilder::SliceRegistration slice{};
        slice.viewId                 = kViewId;
        slice.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
        slice.disableVisibilityCheck = true;
        slice.lod.projection.ScaleY  = 1.0f;
        slice.lod.cameraPos.x       = dist;
        slice.lod.lodHysteresisBand  = kBand;
        builder->RegisterSlice(slice);

        RGBuffer ordering = builder->ScheduleUnifiedScatter(
            frame, "Recycle", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
            sceneRG.Meshes, scene->GetBatchRegistry(), /*materialDepthClass=*/{},
            /*materialColorClass=*/{}, /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{},
            scene->GetInstanceCount(), static_cast<uint32_t>(scene->GetMeshes().size()));
        EXPECT_TRUE(ordering.IsValid());
        frame.MarkOutput(ordering);
        frame.Execute();
        builder->OnFrameSubmitted(frame, frame.SubmissionToken());
        dev->WaitForIdle();
        return prev;
    };

    runFrame(kFarDist, {}); // F1: empty history -> stateless coarse; commits prev=LOD1

    const SliceSample f1 = runFrame(kStillDist, {});
    ASSERT_TRUE(f1.present) << "stats readback did not surface — instrument broken";
    EXPECT_EQ(f1.drawnTriangles, kAllHeldCoarse);
    EXPECT_EQ(f1.lodChanges, 3u) << "first banded frame counts every instance (empty history)";

    const SliceSample f2 = runFrame(kStillDist, {});
    ASSERT_TRUE(f2.present);
    EXPECT_EQ(f2.drawnTriangles, kAllHeldCoarse)
        << "the dwell band must hold the coarse level at a still camera";
    EXPECT_EQ(f2.lodChanges, 0u);

    // GPUScene recycled slot 1 to a new tenant. The camera has NOT moved.
    const SliceSample f3 = runFrame(kStillDist, {1u});
    ASSERT_TRUE(f3.present);
    EXPECT_EQ(f3.drawnTriangles, kAllHeldCoarse)
        << "F3 still holds — the permanent fixed point the reset exists to break";
    EXPECT_EQ(f3.lodChanges, 0u);

    const SliceSample f4 = runFrame(kStillDist, {});
    ASSERT_TRUE(f4.present);
    EXPECT_EQ(f4.drawnTriangles, kSlot1Reset)
        << "the recycled slot's new tenant must take the STATELESS pick: its history "
           "was refilled with kLodNoHistory while slots 0/2 kept theirs";
    EXPECT_EQ(f4.lodChanges, 1u) << "exactly the recycled instance changed level";

    const SliceSample f5 = runFrame(kStillDist, {});
    ASSERT_TRUE(f5.present);
    EXPECT_EQ(f5.drawnTriangles, kSlot1Reset)
        << "the new tenant's own history persists — a reset must not repeat";
    EXPECT_EQ(f5.lodChanges, 0u);

    dev->DestroyBuffer(visPhys);
}

// The crossfade half of the same reset contract, driven end-to-end through the
// PRODUCTION path (EnsureLodFadeBuffer's clearAll -> the scatter pass's fill ->
// the dispatch's first read) rather than a hand-seeded state buffer. A fresh
// view's fade slots must arrive as kLodNoHistory, so an instance whose FIRST pick
// is a coarser level draws one opaque head record instead of dissolving in from
// LOD0 as a tail pair — a pair carries no head record, so a frame that cannot
// issue the tail draw (cold LodCrossfade variant, compiled async) loses the
// instance from colour AND depth entirely.
//
// Instrument: the per-slice drawnTriangles stats channel, which is a LEVEL
// readout — a fading instance contributes BOTH of its levels, so a pair is
// arithmetically distinguishable from a head. F3 is the positive control that
// keeps this falsifiable: it forces a REAL transition out of the adopted state
// and must show a pair, so a green F1/F2 cannot be explained by "the sentinel
// disabled crossfading".
TEST(RGGpuDriven, FirstTouchCrossfadeStateArrivesAsNoHistoryAndAdoptsItsPick)
{
    ScopedEnvVar statsEnv("GE_SCATTER_STATS", "1");

    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);

    auto scene = std::make_unique<GPUScene>(dev.get());
    ASSERT_TRUE(scene->Initialize(256u, 32u));
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;
    if (!builder->IsScatterStatsActive())
        GTEST_SKIP() << "stats scatter variant unavailable";

    // One 2-level mesh, three instances sharing it — so they form ONE batch row
    // of capacity 3. A tail claim is a PAIR bounded by that same capacity
    // (t + 1 < capacity), so exactly one instance can pair and the other two fall
    // back to a head: the frame's triangle sum therefore differs from the
    // no-fade sum by exactly one outgoing level, deterministically and
    // independently of which instance wins the atomic.
    constexpr uint32_t kLod0Indices = 30u; // 10 tri
    constexpr uint32_t kLod1Indices = 12u; //  4 tri
    GPUMesh mesh{};
    mesh.indexCount        = kLod0Indices;
    mesh.vertexCount       = 3u;
    mesh.lodCount          = 2u;
    mesh.boundingRadius    = 1.0f;
    mesh.lodIndexCount[0]  = kLod0Indices;
    mesh.lodIndexOffset[0] = 0u;
    mesh.lodIndexCount[1]  = kLod1Indices;
    mesh.lodIndexOffset[1] = kLod0Indices;
    mesh.lodThreshold[0]   = 0.1f; // radius 1, projScaleY 1 => coverage == 1/dist
    mesh.lodThreshold[1]   = 0.0f;
    const uint32_t meshIdx = scene->AddMesh(mesh);

    for (uint32_t i = 0; i < 3u; ++i)
    {
        GPUInstance inst{};
        inst.materialIndex  = 1u; // one material + one mesh => a single row
        inst.meshIndex      = meshIdx;
        inst.boundingRadius = 1.0f;
        scene->AddInstance(inst);
    }

    constexpr uint32_t kViewId   = 1u;
    constexpr float    kFarDist  = 11.0f; // coverage 0.0909 < 0.1 => LOD1
    constexpr float    kNearDist = 5.0f;  // coverage 0.2         => LOD0
    // Triangle sums over the three instances.
    constexpr uint64_t kAllCoarseHeads = 4u * 3u;             // no fade, all LOD1
    constexpr uint64_t kAllFineHeads   = 10u * 3u;            // no fade, all LOD0
    constexpr uint64_t kOnePairToFine  = (10u + 4u) + 10u * 2u; // one pair + two heads

    BufferDesc vd;
    vd.size  = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

    struct SliceSample
    {
        uint64_t drawnTriangles = 0;
        bool     present        = false;
    };
    uint64_t frameIndex = 0;
    // A held clock: every frame stamps and reads the same nowSeconds, so a fade
    // that starts can never age out, and each frame's shape is decided purely by
    // the fade STATE rather than by elapsed time.
    constexpr float kNow = 1.0f;
    auto runFrame = [&](float dist)
    {
        builder->BeginArenaFrame();
        SliceSample prev{};
        for (const auto& s : builder->GetShadowArcStats())
            if (s.viewId == kViewId && s.cascadeIndex == GPUDrawStreamBuilder::kCascadeIndexNone)
            {
                prev.drawnTriangles = s.drawnTriangles;
                prev.present        = true;
            }

        scene->FlushGPUBuffers();
        builder->SetFrameTimeSeconds(kNow);
        frame.BeginFrame(frameIndex++);
        RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
        const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

        GPUDrawStreamBuilder::SliceRegistration slice{};
        slice.viewId                 = kViewId;
        slice.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
        slice.disableVisibilityCheck = true;
        slice.lod.projection.ScaleY  = 1.0f;
        slice.lod.cameraPos.x       = dist;
        slice.lod.crossfadeDuration  = 0.25f; // engages the tail for this slice
        builder->RegisterSlice(slice);

        RGBuffer ordering = builder->ScheduleUnifiedScatter(
            frame, "FadeFirstTouch", /*rgPassPhase=*/0, vis, sceneRG.Instances,
            sceneRG.ScatterHot, sceneRG.FarSpheres, sceneRG.Meshes, scene->GetBatchRegistry(),
            /*materialDepthClass=*/{}, /*materialColorClass=*/{}, /*meshPoolOrdered=*/{},
            /*orderedToGroup=*/{}, scene->GetInstanceCount(),
            static_cast<uint32_t>(scene->GetMeshes().size()));
        EXPECT_TRUE(ordering.IsValid());
        frame.MarkOutput(ordering);
        frame.Execute();
        builder->OnFrameSubmitted(frame, frame.SubmissionToken());
        dev->WaitForIdle();
        return prev;
    };

    runFrame(kFarDist); // F1: the view's first frame — clearAll fills the sentinel

    const SliceSample f1 = runFrame(kFarDist);
    ASSERT_TRUE(f1.present) << "stats readback did not surface — instrument broken";
    EXPECT_EQ(f1.drawnTriangles, kAllCoarseHeads)
        << "a first-touch pick above LOD0 must adopt that pick as its settled state: "
           "the fade slots arrived as kLodNoHistory, not as a settled LOD0 pair";

    const SliceSample f2 = runFrame(kNearDist);
    ASSERT_TRUE(f2.present);
    EXPECT_EQ(f2.drawnTriangles, kAllCoarseHeads)
        << "F2 re-reads the same held state at the same distance";

    // F3 sampled the kNearDist frame: a REAL transition LOD1 -> LOD0 out of the
    // state F1 adopted. This must pair — otherwise the sentinel has not fixed
    // first touch, it has disabled crossfading.
    const SliceSample f3 = runFrame(kNearDist);
    ASSERT_TRUE(f3.present);
    EXPECT_EQ(f3.drawnTriangles, kOnePairToFine)
        << "a settled instance that changes level MUST still fade (one pair fits a "
           "capacity-3 row); got " << f3.drawnTriangles << ", all-heads would be "
        << kAllFineHeads;

    dev->DestroyBuffer(visPhys);
}

// ── Scatter arena reservation ────────────────────────────────────────────────
// Two pins on what a crossfading call may claim, and on what it must never do
// when that claim does not fit. Both are boundary tests: the arena is one shared
// per-app-frame allocation, and a call that gets its reservation wrong either
// wastes it or drops a whole pass of world geometry.

// A crossfading call reserves tail blocks for the slices that can CLAIM a tail,
// not for every slice. A slice with no perspective term never crossfades
// (sliceCrossfades), so adding one must cost ONE head block — not a head block
// plus a dead tail block. Instrument: a second call's record base in the same
// app frame IS the first call's claim, so the delta between the two setups
// measures the reservation directly.
TEST(RGGpuDriven, TailBlocksAreReservedOnlyForTailCapableSlices)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;

    FramePools pools(dev.get());
    BufferDesc vd;
    vd.size  = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());

    constexpr uint32_t kInstancesPerRow = 4u;
    BatchRegistry registry;
    for (uint32_t i = 0; i < kInstancesPerRow; ++i)
        registry.OnInstanceAdded(/*materialIndex=*/0u, /*meshIndex=*/0u, /*mirrored=*/false);

    // Schedule `extraOrthoSlices` non-crossfading colour slices beside one
    // crossfading camera slice, then schedule a SECOND call in the same app frame
    // and report where its head records landed — i.e. how much the first claimed.
    // Distinct viewIds so no two slices share a range-map key.
    auto probeClaimBytes = [&](uint32_t extraOrthoSlices) -> uint64_t
    {
        RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);
        RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
        const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);
        builder->BeginArenaFrame();

        GPUDrawStreamBuilder::SliceRegistration camera{};
        camera.viewId                 = 1u;
        camera.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
        camera.disableVisibilityCheck = true;
        camera.lod.projection.ScaleY  = 1.0f;  // perspective => tail-capable
        camera.lod.crossfadeDuration  = 0.25f;
        builder->RegisterSlice(camera);
        for (uint32_t i = 0; i < extraOrthoSlices; ++i)
        {
            GPUDrawStreamBuilder::SliceRegistration ortho = camera;
            ortho.viewId         = 2u + i;
            ortho.lod.projection.ScaleY = 0.0f; // ScaleY 0, as an editor 2D view => never crossfades
            builder->RegisterSlice(ortho);
        }
        const RGBuffer first = builder->ScheduleUnifiedScatter(
            frame, "ArenaA", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
            sceneRG.Meshes, registry, /*materialDepthClass=*/{}, /*materialColorClass=*/{},
            /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{}, 8u,
            static_cast<uint32_t>(scene->GetMeshes().size()));
        EXPECT_TRUE(first.IsValid());

        GPUDrawStreamBuilder::SliceRegistration probe = camera;
        probe.viewId                = 900u;
        probe.lod.crossfadeDuration = 0.0f;    // a plain call, so its own claim is minimal
        builder->RegisterSlice(probe);
        const RGBuffer second = builder->ScheduleUnifiedScatter(
            frame, "ArenaB", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
            sceneRG.Meshes, registry, /*materialDepthClass=*/{}, /*materialColorClass=*/{},
            /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{}, 8u,
            static_cast<uint32_t>(scene->GetMeshes().size()));
        EXPECT_TRUE(second.IsValid());
        const auto probeRange = builder->FindBatchDrawRange(
            900u, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 0u,
            GPUDrawStreamBuilder::SlicePhase::A);
        EXPECT_TRUE(probeRange.IsValid());
        return probeRange.even.cmdByteOffset;
    };

    const uint64_t oneSlice  = probeClaimBytes(0u);
    const uint64_t twoSlices = probeClaimBytes(1u);
    ASSERT_GT(oneSlice, 0u) << "the probe call must land after the first call's claim";

    // One crossfading camera slice claims head + tail, so half that claim is one
    // record block. Adding a tail-incapable slice must add exactly one more.
    // Under uniform tail striding the delta was two blocks: the added slice
    // reserved a tail region it can never write.
    const uint64_t oneBlockBytes = oneSlice / 2u;
    EXPECT_EQ(twoSlices - oneSlice, oneBlockBytes)
        << "a slice that cannot claim a tail must add ONE record block, not two: "
           "one-slice claim " << oneSlice << " B, two-slice claim " << twoSlices << " B";

    dev->DestroyBuffer(visPhys);
}

// A schedule call whose claim does not fit the arena must RESIZE and proceed,
// never publish nothing. An invalid ordering drops every draw of that pass for
// the frame — the frame presents with its world geometry missing — and the
// crossfade's extra tail block is exactly what pushes a large scene past the
// initial capacity, so this is the reachable case rather than a hypothetical.
TEST(RGGpuDriven, AnArenaClaimTooLargeForTheInitialCapacityGrowsInsteadOfSkipping)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;

    FramePools pools(dev.get());
    BufferDesc vd;
    vd.size  = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());

    // Sized to straddle the initial record capacity the way the shipped scene
    // does: it FITS as head blocks alone and does not once every slice also owns
    // a tail block. Registry counts are the row capacities, so this costs one
    // hash-map increment per instance and no GPU memory of its own — the
    // dispatch still runs over the 8 instances passed below.
    constexpr uint32_t kRecordsPerSlice = 200000u;
    constexpr uint32_t kSlices          = 3u;
    static_assert(kSlices * kRecordsPerSlice < (1u << 20),
                  "the head-only claim must fit, or the test proves nothing about the tail");
    static_assert(2u * kSlices * kRecordsPerSlice > (1u << 20),
                  "the head+tail claim must NOT fit, or the growth path never engages");
    BatchRegistry registry;
    for (uint32_t i = 0; i < kRecordsPerSlice; ++i)
        registry.OnInstanceAdded(/*materialIndex=*/0u, /*meshIndex=*/0u, /*mirrored=*/false);

    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(0);
    RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
    const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);
    builder->BeginArenaFrame();
    for (uint32_t i = 0; i < kSlices; ++i)
    {
        GPUDrawStreamBuilder::SliceRegistration s{};
        s.viewId                 = 1u + i;
        s.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
        s.disableVisibilityCheck = true;
        s.lod.projection.ScaleY  = 1.0f;
        s.lod.crossfadeDuration  = 0.25f;
        builder->RegisterSlice(s);
    }
    const RGBuffer ordering = builder->ScheduleUnifiedScatter(
        frame, "ArenaGrow", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
        sceneRG.Meshes, registry, /*materialDepthClass=*/{}, /*materialColorClass=*/{},
        /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{}, 8u,
        static_cast<uint32_t>(scene->GetMeshes().size()));

    ASSERT_TRUE(ordering.IsValid())
        << "an over-capacity claim skipped the pass instead of resizing the arena";
    for (uint32_t i = 0; i < kSlices; ++i)
    {
        const auto range = builder->FindBatchDrawRange(
            1u + i, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, 0u,
            GPUDrawStreamBuilder::SlicePhase::A);
        ASSERT_TRUE(range.IsValid()) << "slice " << i << " published no consumer range";
        EXPECT_TRUE(range.evenTail.IsPresent())
            << "slice " << i << ": the resized arena must still carry the crossfade tail";
    }

    // The new buffers must be bindable and dispatchable, not merely allocated.
    frame.MarkOutput(ordering);
    frame.Execute();
    dev->WaitForIdle();

    dev->DestroyBuffer(visPhys);
}

namespace
{
// Three visible instances of one triangle with material 0. Each app frame schedules one color slice of the view
// in phase A and one in phase B, as the world's two culling generations do. The test's registry, not the scene,
// sets the records, cursors and table bytes that each call claims.
class GrowthFrameHarness
{
  public:
    static constexpr uint32_t kViewId    = 1u;
    static constexpr uint32_t kInstances = 3u;

    explicit GrowthFrameHarness(IDevice& dev)
        : m_Dev(dev), m_Pools(&dev), m_Frame(&dev, &m_Pools.Persistent, &m_Pools.Transient, &m_Pools.Ring),
          m_Scene(&dev), m_Builder(&dev)
    {
        GPUScene::SetCullingShaderLoader(&TestShaderLoader);
        GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    }

    ~GrowthFrameHarness()
    {
        m_Dev.WaitForIdle();
        for (const BufferHandle buffer : {m_Visibility, m_Counts[0], m_Counts[1]})
            if (buffer.IsValid())
                m_Dev.DestroyBuffer(buffer);
    }

    bool Initialize()
    {
        if (!m_Scene.Initialize(256u, 32u) || !m_Builder.Initialize() || !m_Builder.GetOrCreateScatterPipeline().IsValid())
            return false;
        GPUMesh mesh{};
        mesh.indexCount        = 3u;
        mesh.vertexCount       = 3u;
        mesh.lodCount          = 1u;
        mesh.boundingRadius    = 1.0f;
        mesh.lodIndexCount[0]  = 3u;
        mesh.lodIndexOffset[0] = 0u;
        m_MeshIndex = m_Scene.AddMesh(mesh);
        for (uint32_t instance = 0; instance < kInstances; ++instance)
        {
            GPUInstance row{};
            row.materialIndex  = 0u;
            row.meshIndex      = m_MeshIndex;
            row.boundingRadius = 1.0f;
            m_Scene.AddInstance(row);
        }
        m_Scene.FlushGPUBuffers();
        BufferDesc visibility;
        visibility.size        = kInstances * sizeof(uint32_t);
        visibility.usage       = static_cast<uint32_t>(BufferUsage::Storage);
        visibility.memoryUsage = BufferMemoryUsage::Upload;
        m_Visibility = m_Dev.CreateBuffer(visibility);
        const std::array<uint32_t, kInstances> visible{1u, 1u, 1u};
        if (m_Visibility.IsValid())
            m_Dev.UpdateBuffer(m_Visibility, 0, sizeof(visible), visible.data());
        m_Counts[0] = m_Dev.CreateReadbackBuffer(sizeof(uint32_t), "GrowthFrame.CountA");
        m_Counts[1] = m_Dev.CreateReadbackBuffer(sizeof(uint32_t), "GrowthFrame.CountB");
        return m_Visibility.IsValid() && m_Counts[0].IsValid() && m_Counts[1].IsValid();
    }

    uint32_t MeshIndex() const { return m_MeshIndex; }
    GPUDrawStreamBuilder& Builder() { return m_Builder; }

    // One app frame over `registry`, with draw consolidation when it has a mesh order and pool groups. Returns the
    // head draw count of material 0 that each call left after the frame, phase A first; 0 for a call that published
    // no range.
    std::array<uint32_t, 2> RunFrame(const BatchRegistry& registry, std::span<const uint32_t> meshPoolOrdered = {},
                                     std::span<const uint32_t> orderedToGroup = {})
    {
        m_Frame.BeginFrame(m_FrameIndex++);
        const RGBuffer vis = m_Frame.ImportExternalBuffer("Vis", m_Visibility);
        const GPUScene::GPUSceneFrameRG sceneRG = m_Scene.ImportFrameResources(m_Frame);
        m_Builder.BeginArenaFrame();
        std::array<bool, 2> copied{};
        for (uint32_t p = 0; p < 2u; ++p)
        {
            GPUDrawStreamBuilder::SliceRegistration slice{};
            slice.viewId = kViewId;
            slice.phase  = p == 0u ? GPUDrawStreamBuilder::SlicePhase::A : GPUDrawStreamBuilder::SlicePhase::B;
            m_Builder.RegisterSlice(slice);
            const RGBuffer ordering = m_Builder.ScheduleUnifiedScatter(
                m_Frame, p == 0u ? "Growth.A" : "Growth.B", /*rgPassPhase=*/0, vis, sceneRG.Instances,
                sceneRG.ScatterHot, sceneRG.FarSpheres, sceneRG.Meshes, registry, /*materialDepthClass=*/{},
                /*materialColorClass=*/{}, meshPoolOrdered, orderedToGroup, kInstances,
                static_cast<uint32_t>(m_Scene.GetMeshes().size()));
            Ranges[p] = m_Builder.FindBatchDrawRange(kViewId, GPUDrawStreamBuilder::kCascadeIndexNone, 0u, m_MeshIndex,
                                                     slice.phase);
            if (ordering.IsValid() && Ranges[p].even.IsPresent())
            {
                CopyHeadCount(ordering, Ranges[p], m_Counts[p], p == 0u ? "GrowthFrame.CountA" : "GrowthFrame.CountB");
                copied[p] = true;
            }
        }
        m_Frame.Execute();
        m_Builder.OnFrameSubmitted(m_Frame, m_Frame.SubmissionToken());
        m_Dev.WaitForIdle();
        std::array<uint32_t, 2> draws{};
        for (uint32_t p = 0; p < 2u; ++p)
        {
            if (!copied[p])
                continue;
            const auto* mapped = static_cast<const uint32_t*>(m_Dev.MapBuffer(m_Counts[p]));
            draws[p] = mapped ? *mapped : 0u;
            m_Dev.UnmapBuffer(m_Counts[p]);
        }
        return draws;
    }

    // The ranges of material 0 that the last frame's calls published, phase A first.
    std::array<GPUDrawStreamBuilder::BatchDrawRange, 2> Ranges{};

  private:
    void CopyHeadCount(RGBuffer ordering, const GPUDrawStreamBuilder::BatchDrawRange& range, BufferHandle destination,
                       const char* name)
    {
        const RGBuffer read = m_Frame.ImportExternalBuffer(name, destination);
        m_Frame.AddPass(
            name, 0,
            [&](RGPassBuilder& p)
            {
                p.Read(ordering);
                p.Write(read, RGBufferWrite::CopyDst);
            },
            [countBuffer = range.countBuffer, offset = range.even.countByteOffset, destination](RGContext& ctx)
            {
                // The graph does not track the count buffer, so make the scatter's writes visible to the copy.
                ctx.Cmd->Barrier(ResourceBarrier::CreateMemoryBarrier(
                    static_cast<uint64_t>(PipelineStageMask::Transfer)
                        | static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                    static_cast<uint64_t>(PipelineStageMask::Transfer),
                    static_cast<uint64_t>(ResourceAccessMask::TransferWrite)
                        | static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
                    static_cast<uint64_t>(ResourceAccessMask::TransferRead)));
                ctx.Cmd->CopyBuffer(countBuffer, destination, sizeof(uint32_t), offset, 0);
            });
        m_Frame.MarkOutput(read);
    }

    IDevice&             m_Dev;
    FramePools           m_Pools;
    RGFrame              m_Frame;
    GPUScene             m_Scene;
    GPUDrawStreamBuilder m_Builder;
    BufferHandle         m_Visibility{};
    std::array<BufferHandle, 2> m_Counts{};
    uint32_t             m_MeshIndex  = 0;
    uint64_t             m_FrameIndex = 0;
};

// Counts the [GPUDrawStream] error lines and growth lines that the logger writes while it lives.
class DrawStreamLogCounter
{
  public:
    DrawStreamLogCounter()
    {
        Logger::Log::Initialize({});
        auto sink = std::make_unique<Logger::CallbackSink>();
        m_Sink = sink.get();
        m_CallbackId = m_Sink->RegisterCallback(
            [counts = m_Counts](const Logger::LogMessage& message)
            {
                if (message.Message.find("[GPUDrawStream]") == std::string::npos)
                    return;
                if (message.Level >= Logger::LogLevel::Error)
                    counts->Errors.fetch_add(1);
                else if (message.Level == Logger::LogLevel::Info
                         && message.Message.find("[GPUDrawStream] growing") != std::string::npos)
                    counts->Growths.fetch_add(1);
                else if (message.Level == Logger::LogLevel::Info
                         && message.Message.find("[GPUDrawStream] longest draw run") != std::string::npos)
                    counts->LongestRuns.fetch_add(1);
            });
        Logger::Log::AddSink(std::move(sink));
    }
    ~DrawStreamLogCounter() { m_Sink->UnregisterCallback(m_CallbackId); }

    int Errors() const
    {
        Logger::Log::Flush();
        return m_Counts->Errors.load();
    }
    int Growths() const
    {
        Logger::Log::Flush();
        return m_Counts->Growths.load();
    }
    int LongestRuns() const
    {
        Logger::Log::Flush();
        return m_Counts->LongestRuns.load();
    }

  private:
    struct Counts
    {
        std::atomic<int> Errors{0};
        std::atomic<int> Growths{0};
        std::atomic<int> LongestRuns{0};
    };
    std::shared_ptr<Counts> m_Counts = std::make_shared<Counts>();
    Logger::CallbackSink*   m_Sink   = nullptr;
    std::uint64_t           m_CallbackId = 0;
};

// Material 0 holds `materialZero` instances and materials 1 to `materials` - 1 hold one each, all of one mesh.
BatchRegistry MakeGrowthRegistry(uint32_t meshIndex, uint32_t materialZero, uint32_t materials)
{
    BatchRegistry registry;
    for (uint32_t i = 0; i < materialZero; ++i)
        registry.OnInstanceAdded(0u, meshIndex, /*mirrored=*/false);
    for (uint32_t m = 1; m < materials; ++m)
        registry.OnInstanceAdded(m, meshIndex, /*mirrored=*/false);
    return registry;
}
} // namespace

// The phase-B call of a frame needs more records than the arena holds after the phase-A call, as a large scene
// does in its first frame. The arena grows before that call claims, so both calls draw in that frame, and the
// growth logs one information line and no error.
TEST(RGGpuDriven, ACallPastTheRecordArenaGrowsItAndEveryCallOfTheFrameDraws)
{
    RG_REQUIRE_DEVICE(dev);
    GrowthFrameHarness h(*dev);
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!h.Initialize())
        GTEST_SKIP() << kHarnessNotInitialized;
    // One call claims one block of the registry's records: the first fits the first arena, two do not.
    constexpr uint32_t kRecordsPerCall = 600'000u;
    static_assert(kRecordsPerCall < (1u << 20) && 2u * kRecordsPerCall > (1u << 20));
    const BatchRegistry registry = MakeGrowthRegistry(h.MeshIndex(), kRecordsPerCall, 1u);
    const DrawStreamLogCounter log;

    const std::array<uint32_t, 2> draws = h.RunFrame(registry);
    EXPECT_EQ(draws[0], GrowthFrameHarness::kInstances) << "the phase-A call draws";
    EXPECT_EQ(draws[1], GrowthFrameHarness::kInstances) << "the phase-B call draws in the frame that grows the arena";
    EXPECT_NE(h.Ranges[0].recordBuffer, h.Ranges[1].recordBuffer)
        << "control: the arena grows between the two calls, so the phase-A call keeps the records it was declared with";
    if (dev->GetCapabilities().supportsBufferDeviceAddress)
        EXPECT_NE(h.Ranges[0].indirectionAddress, h.Ranges[1].indirectionAddress)
            << "each range names the indirection that its own records index";
    EXPECT_EQ(log.Errors(), 0) << "a growth is not an error";
    EXPECT_EQ(log.Growths(), 1) << "one information line names the old and the new size";
}

// A scene whose runs pass one block of the row sums names its longest run once, and again only when the run
// doubles: a scene that streams its rows in does not fill the log.
TEST(RGGpuDriven, TheLongestDrawRunIsLoggedOnceForEachDoubling)
{
    RG_REQUIRE_DEVICE(dev);
    GrowthFrameHarness h(*dev);
    ASSERT_TRUE(ScatterPackagesLoad());
    ASSERT_TRUE(PackagesLoad({kGroupCompactPackage}));
    if (!h.Initialize())
        GTEST_SKIP() << kHarnessNotInitialized;
    const DrawStreamLogCounter log;
    // One material over `meshes` meshes of one pool group: one run with a row for each mesh.
    const auto runOf = [&](uint32_t meshes)
    {
        BatchRegistry registry = MakeGrowthRegistry(h.MeshIndex(), GrowthFrameHarness::kInstances, 1u);
        for (uint32_t mesh = 1; mesh < meshes; ++mesh)
            registry.OnInstanceAdded(0u, mesh, /*mirrored=*/false);
        std::vector<uint32_t> ordered(meshes);
        std::iota(ordered.begin(), ordered.end(), 0u);
        h.RunFrame(registry, ordered, std::vector<uint32_t>(meshes, 0u));
        return log.LongestRuns();
    };
    EXPECT_EQ(runOf(100u), 0) << "one block of row sums covers the run";
    EXPECT_EQ(runOf(300u), 1);
    EXPECT_EQ(runOf(300u), 1) << "the same run again";
    EXPECT_EQ(runOf(500u), 1);
    EXPECT_EQ(runOf(600u), 2) << "twice the last logged length";
}

// The two calls of a frame upload more batch-table bytes than the ring can hold for each frame that the GPU may
// still read, as a second view does at the start of Play. The ring grows before the second call uploads, so no
// upload laps a table in flight, and the growth logs one information line and no error.
TEST(RGGpuDriven, AFramePastTheTableRingHeadroomGrowsTheRingBeforeItsUpload)
{
    RG_REQUIRE_DEVICE(dev);
    GrowthFrameHarness h(*dev);
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!h.Initialize())
        GTEST_SKIP() << kHarnessNotInitialized;
    // 10,000 rows of 16 B: one call's tables fit the first 1 MiB ring for five frames in flight, two do not.
    const BatchRegistry registry = MakeGrowthRegistry(h.MeshIndex(), GrowthFrameHarness::kInstances, 10'000u);
    const DrawStreamLogCounter log;

    const std::array<uint32_t, 2> draws = h.RunFrame(registry);
    EXPECT_EQ(draws[0], GrowthFrameHarness::kInstances);
    EXPECT_EQ(draws[1], GrowthFrameHarness::kInstances);
    EXPECT_EQ(log.Errors(), 0) << "the ring grows before the upload that would lap it, and a growth is not an error";
    EXPECT_EQ(log.Growths(), 1) << "the ring grows in the frame that needs it, with one information line";
}

// The cursors grow between the two calls of a frame. The stats slot of the frame does not depend on the cursors, so
// the reading of that frame has the records of both calls.
TEST(RGGpuDriven, AFrameWhoseCursorsGrowBetweenItsCallsReadsTheRecordsOfBoth)
{
    RG_REQUIRE_DEVICE(dev);
    GrowthFrameHarness h(*dev);
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!h.Initialize())
        GTEST_SKIP() << kHarnessNotInitialized;
    // 20,000 rows take a cursor and a row sum each per call: one call fits the first 65,536 entries, two do not.
    const BatchRegistry registry = MakeGrowthRegistry(h.MeshIndex(), GrowthFrameHarness::kInstances, 20'000u);

    h.RunFrame(registry);
    ASSERT_NE(h.Ranges[0].countBuffer, h.Ranges[1].countBuffer) << "control: the cursors grow between the two calls";
    // The next BeginArenaFrame reduces the frame before it.
    h.RunFrame(registry);
    const std::vector<GPUDrawStreamBuilder::ShadowArcSliceStat>& reading = h.Builder().GetShadowArcStats();
    ASSERT_EQ(reading.size(), 2u);
    for (const GPUDrawStreamBuilder::ShadowArcSliceStat& stat : reading)
    {
        EXPECT_EQ(stat.frame, 1u);
        EXPECT_EQ(stat.passedCasters, GrowthFrameHarness::kInstances) << "phase " << static_cast<uint32_t>(stat.phase);
    }
}

#if defined(RENDERING_HAS_VULKAN)
namespace
{
// Keeps the size of the newest stats readback slot.
class StatsSlotSizeDevice final : public VulkanDevice
{
  public:
    BufferHandle CreateBuffer(const BufferDesc& desc) override
    {
        if (desc.debugName && std::string_view(desc.debugName) == "GPUDrawStream.StatsReadback")
            StatsSlotBytes = desc.size;
        return VulkanDevice::CreateBuffer(desc);
    }
    size_t StatsSlotBytes = 0;
};
} // namespace

// A frame copies its stats rows to the CPU, one for each slice, and nothing for a table row: the slot that takes the
// copy has no room for more, also after the cursors grew for a scene with many rows.
TEST(RGGpuDriven, TheStatsSlotHoldsTheRowsOfTheSlicesForAnyNumberOfTableRows)
{
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableDynamicRendering = true;
    StatsSlotSizeDevice dev;
    if (!dev.Initialize(desc))
        GTEST_SKIP() << "no headless device available";
    {
        GrowthFrameHarness h(dev);
        ASSERT_TRUE(ScatterPackagesLoad());
        if (!h.Initialize())
            GTEST_SKIP() << kHarnessNotInitialized;
        constexpr size_t kSlotBytes =
            GPUDrawStreamBuilder::kStatsSliceCapacity * sizeof(GPUDrawStreamBuilder::ScatterSliceStats);
        for (const uint32_t rows : {1u, 40'000u})
        {
            h.RunFrame(MakeGrowthRegistry(h.MeshIndex(), GrowthFrameHarness::kInstances, rows));
            EXPECT_EQ(dev.StatsSlotBytes, kSlotBytes) << rows << " table rows";
        }
    }
    dev.Shutdown();
}
#endif

// The crossfade tail census (GetLiveTailObservation) is what elision suppression
// lifts on, and a FALSE zero there freezes a record pair permanently. A slice
// whose stats row falls past kStatsSliceCapacity gets no binding, so the reduce
// cannot read its tail record count — for a TAIL-CAPABLE slice that must
// surface as an invalid reading, never as a zero count.
//
// Two arms in one test on purpose. The small arm is the control that proves the
// reduce produces a reading here at all; it also arms the over-capacity arm,
// because a census SURVIVES a reduce that merely could not run (see
// ReduceShadowArcStats). So the second arm only reads invalid if the reduce
// actively invalidated it — an unobservable tail must not ride a stale valid
// reading forward.
TEST(RGGpuDriven, ATailCapableSliceWithNoStatsBindingInvalidatesTheCensus)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
    auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;

    // One mesh + two instances on one material, so the batch registry carries a
    // real row: an empty registry publishes no ordering and the call would prove
    // nothing about the census.
    GPUMesh mesh{};
    mesh.indexCount        = 3u;
    mesh.vertexCount       = 3u;
    mesh.lodCount          = 1u;
    mesh.boundingRadius    = 1.0f;
    mesh.lodIndexCount[0]  = 3u;
    mesh.lodIndexOffset[0] = 0u;
    const uint32_t meshIdx = scene->AddMesh(mesh);
    for (uint32_t i = 0; i < 2u; ++i)
    {
        GPUInstance inst{};
        inst.materialIndex  = 1u;
        inst.meshIndex      = meshIdx;
        inst.boundingRadius = 1.0f;
        scene->AddInstance(inst);
    }

    FramePools pools(dev.get());
    BufferDesc vd;
    vd.size  = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());

    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    uint64_t frameIndex = 0;

    // One app frame of `sliceCount` crossfading CAMERA slices, then the next
    // frame's BeginArenaFrame reduces it. `ok` reports whether the frame actually
    // dispatched — an invalid ordering must never reach MarkOutput.
    bool ok = false;
    auto censusAfterAFrameOf = [&](uint32_t sliceCount)
    {
        builder->BeginArenaFrame();
        scene->FlushGPUBuffers();
        frame.BeginFrame(frameIndex++);
        RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
        const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);
        for (uint32_t i = 0; i < sliceCount; ++i)
        {
            GPUDrawStreamBuilder::SliceRegistration s{};
            s.viewId                 = 1u + i;
            s.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
            s.disableVisibilityCheck = true;
            s.lod.projection.ScaleY  = 1.0f; // perspective + auto LOD == tail-capable
            s.lod.crossfadeDuration  = 0.25f;
            builder->RegisterSlice(s);
        }
        const RGBuffer ordering = builder->ScheduleUnifiedScatter(
            frame, "Census", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
            sceneRG.Meshes, scene->GetBatchRegistry(), /*materialDepthClass=*/{},
            /*materialColorClass=*/{}, /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{},
            scene->GetInstanceCount(), static_cast<uint32_t>(scene->GetMeshes().size()));
        ok = ordering.IsValid();
        if (ok)
        {
            frame.MarkOutput(ordering);
            frame.Execute();
            builder->OnFrameSubmitted(frame, frame.SubmissionToken());
            dev->WaitForIdle(); // the reduce below is fence-gated on this
        }
        builder->BeginArenaFrame();
        return builder->GetLiveTailObservation();
    };

    // CONTROL: every slice fits the stats array, so the census is readable.
    const auto small = censusAfterAFrameOf(4u);
    ASSERT_TRUE(ok) << "control frame published no ordering";
    ASSERT_TRUE(small.valid)
        << "control arm produced no reading — the over-capacity arm below would then "
           "pass for the wrong reason; this environment cannot run this test";
    EXPECT_EQ(small.recomputeCount, builder->GetScatterRecomputeCount())
        << "a census must be stamped with the recompute count it covers";

    // The real case: more tail-capable slices than the stats array holds.
    const uint32_t overCapacity = GPUDrawStreamBuilder::kStatsSliceCapacity + 1u;
    const auto over = censusAfterAFrameOf(overCapacity);
    ASSERT_TRUE(ok) << "over-capacity frame published no ordering — it must still "
                       "dispatch; only the ATTRIBUTION is lost";
    EXPECT_FALSE(over.valid)
        << "a tail-capable slice the reduce cannot read must invalidate the whole "
           "census; reporting its tail as 0 would elide the scatter with a live "
           "pair retained and freeze it mid-dissolve";

    dev->DestroyBuffer(visPhys);
}

// ---- Rendered level and phase history (S4) --------------------------------
//
// The scatter keeps a per-(view, instance) record of the level and crossfade
// phase it last RENDERED, for a consumer that pairs this frame's surface with
// the previous frame's. Two properties are builder-side rather than shader-side
// and are driven here end to end: nothing is allocated until a view asks, and
// the two halves swap roles only after a frame that was actually recorded.
namespace
{
GPUMesh MakeRenderedHistoryMesh()
{
    GPUMesh m{};
    m.indexCount        = 30u;
    m.vertexCount       = 3u;
    m.lodCount          = 1u;
    m.boundingRadius    = 1.0f;
    m.lodIndexCount[0]  = 30u;
    m.lodIndexOffset[0] = 0u;
    return m;
}

GPUInstance MakeRenderedHistoryInstance(uint32_t materialIndex, uint32_t meshIndex)
{
    GPUInstance inst{};
    inst.materialIndex  = materialIndex;
    inst.meshIndex      = meshIndex;
    inst.boundingRadius = 1.0f;
    return inst;
}
} // namespace

// The no-consumer promise, measured rather than argued: these buffers are
// created straight on the device, so the render graph's resource list cannot
// report them and the builder's own count is the instrument. A view that does
// not ask holds none, and a view that stops asking gives its pair back.
TEST(RGGpuDriven, RenderedHistoryStaysUnallocatedUntilAViewAsksForIt)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);

    auto scene = std::make_unique<GPUScene>(dev.get());
    ASSERT_TRUE(scene->Initialize(256u, 32u));
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;

    const uint32_t mesh = scene->AddMesh(MakeRenderedHistoryMesh());
    scene->AddInstance(MakeRenderedHistoryInstance(1u, mesh));

    BufferDesc vd;
    vd.size  = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

    uint64_t frameIndex = 0;
    auto runFrame = [&](bool requestHistory, bool execute)
    {
        builder->BeginArenaFrame();
        scene->FlushGPUBuffers();
        frame.BeginFrame(frameIndex++);
        RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
        const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

        GPUDrawStreamBuilder::SliceRegistration slice{};
        slice.viewId                 = 1u;
        slice.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
        slice.disableVisibilityCheck = true;
        slice.lod.projection.ScaleY  = 1.0f;
        slice.lod.cameraPos.x       = 5.0f;
        slice.lod.renderedLevelHistoryRequested = requestHistory;
        builder->RegisterSlice(slice);

        RGBuffer ordering = builder->ScheduleUnifiedScatter(
            frame, "History", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
            sceneRG.Meshes, scene->GetBatchRegistry(), /*materialDepthClass=*/{},
            /*materialColorClass=*/{}, /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{},
            scene->GetInstanceCount(), static_cast<uint32_t>(scene->GetMeshes().size()));
        EXPECT_TRUE(ordering.IsValid());
        if (!execute)
            return; // declared, then abandoned: nothing is recorded or submitted
        frame.MarkOutput(ordering);
        frame.Execute();
        dev->WaitForIdle();
    };

    runFrame(/*requestHistory=*/false, /*execute=*/true);
    runFrame(/*requestHistory=*/false, /*execute=*/true);
    EXPECT_EQ(builder->IntrospectScatter().RenderedHistoryViews, 0u)
        << "a view that does not ask must allocate no history at all";
    EXPECT_EQ(builder->IntrospectScatter().RenderedHistoryRotations, 0u);

    runFrame(/*requestHistory=*/true, /*execute=*/true);
    EXPECT_EQ(builder->IntrospectScatter().RenderedHistoryViews, 1u)
        << "asking allocates exactly one pair, for the asking view";

    runFrame(/*requestHistory=*/false, /*execute=*/true);
    EXPECT_EQ(builder->IntrospectScatter().RenderedHistoryViews, 0u)
        << "a view that stops asking releases its pair rather than holding it";

    builder->Shutdown();
    dev->DestroyBuffer(visPhys);
}

// A sample may only become a later frame's PREVIOUS if the frame that produced
// it was actually submitted. The rotation is what decides that here, and it is
// keyed to the scatter pass's exec closure — which runs from RGFrame::Execute
// and from nowhere else — rather than to the declare that schedules it.
//
// The sequence is its own control: the count advances on the frames around the
// abandoned one, so a flat reading cannot be explained by a dead counter.
TEST(RGGpuDriven, DeclaredButUnsubmittedFrameNeverBecomesTheNextFramesPrevious)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);

    auto scene = std::make_unique<GPUScene>(dev.get());
    ASSERT_TRUE(scene->Initialize(256u, 32u));
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;

    const uint32_t mesh = scene->AddMesh(MakeRenderedHistoryMesh());
    scene->AddInstance(MakeRenderedHistoryInstance(1u, mesh));

    BufferDesc vd;
    vd.size  = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

    uint64_t frameIndex = 0;
    auto runFrame = [&](bool execute)
    {
        builder->BeginArenaFrame();
        scene->FlushGPUBuffers();
        frame.BeginFrame(frameIndex++);
        RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
        const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

        GPUDrawStreamBuilder::SliceRegistration slice{};
        slice.viewId                 = 1u;
        slice.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
        slice.disableVisibilityCheck = true;
        slice.lod.projection.ScaleY  = 1.0f;
        slice.lod.cameraPos.x       = 5.0f;
        slice.lod.renderedLevelHistoryRequested = true;
        builder->RegisterSlice(slice);

        RGBuffer ordering = builder->ScheduleUnifiedScatter(
            frame, "History", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
            sceneRG.Meshes, scene->GetBatchRegistry(), /*materialDepthClass=*/{},
            /*materialColorClass=*/{}, /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{},
            scene->GetInstanceCount(), static_cast<uint32_t>(scene->GetMeshes().size()));
        EXPECT_TRUE(ordering.IsValid());
        if (!execute)
            return;
        frame.MarkOutput(ordering);
        frame.Execute();
        dev->WaitForIdle();
    };
    auto rotations = [&] { return builder->IntrospectScatter().RenderedHistoryRotations; };

    runFrame(/*execute=*/true); // first frame: the pair is created, nothing to rotate
    EXPECT_EQ(rotations(), 0u);

    runFrame(/*execute=*/true);
    EXPECT_EQ(rotations(), 1u) << "a recorded frame's buffer becomes the next frame's previous";

    // Declared and abandoned. Its own declare rotates on the RECORDED frame
    // before it, and then it writes nothing.
    runFrame(/*execute=*/false);
    const uint64_t afterAbandoned = rotations();
    EXPECT_EQ(afterAbandoned, 2u);

    runFrame(/*execute=*/true);
    EXPECT_EQ(rotations(), afterAbandoned)
        << "the abandoned frame recorded nothing, so its buffer must not become "
           "this frame's previous — the last SUBMITTED frame's stays";

    runFrame(/*execute=*/true);
    EXPECT_EQ(rotations(), afterAbandoned + 1u)
        << "and the rotation resumes on the frame after a recorded one, so the "
           "flat step above is the gate rather than a dead counter";

    builder->Shutdown();
    dev->DestroyBuffer(visPhys);
}

// The request travels on ViewLODParams, which is per slice, while the pair is
// per view — and one view registers several camera slices in a frame (the two
// culling phases). A view keeps its pair while ANY camera slice of the frame
// asks for it: a sibling slice that does not ask must neither retire the pair
// the asking slice just bound nor force it to be recreated every frame.
TEST(RGGpuDriven, RenderedHistorySurvivesASiblingSliceThatDoesNotAsk)
{
    RG_REQUIRE_DEVICE(dev);
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);

    auto scene = std::make_unique<GPUScene>(dev.get());
    ASSERT_TRUE(scene->Initialize(256u, 32u));
    auto builder = std::make_unique<GPUDrawStreamBuilder>(dev.get());
    ASSERT_TRUE(builder->Initialize());
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!builder->GetOrCreateScatterPipeline().IsValid())
        GTEST_SKIP() << kScatterPipelineNotCreated;

    const uint32_t mesh = scene->AddMesh(MakeRenderedHistoryMesh());
    scene->AddInstance(MakeRenderedHistoryInstance(1u, mesh));

    BufferDesc vd;
    vd.size  = 4096;
    vd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle visPhys = dev->CreateBuffer(vd);
    ASSERT_TRUE(visPhys.IsValid());

    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

    uint64_t frameIndex = 0;
    // Two camera slices of one view per frame. The non-asking sibling is
    // registered FIRST so a release-on-first-sight implementation would either
    // retire the pair before the asking slice binds it or recreate it fresh.
    auto runFrame = [&](bool siblingAsks)
    {
        builder->BeginArenaFrame();
        scene->FlushGPUBuffers();
        frame.BeginFrame(frameIndex++);
        RGBuffer vis = frame.ImportExternalBuffer("Vis", visPhys);
        const GPUScene::GPUSceneFrameRG sceneRG = scene->ImportFrameResources(frame);

        GPUDrawStreamBuilder::SliceRegistration sibling{};
        sibling.viewId                 = 1u;
        sibling.cascadeIndex           = GPUDrawStreamBuilder::kCascadeIndexNone;
        sibling.disableVisibilityCheck = true;
        sibling.lod.projection.ScaleY  = 1.0f;
        sibling.lod.cameraPos.x       = 5.0f;
        sibling.lod.renderedLevelHistoryRequested = siblingAsks;
        builder->RegisterSlice(sibling);
        GPUDrawStreamBuilder::SliceRegistration asking = sibling;
        asking.lod.renderedLevelHistoryRequested = true;
        builder->RegisterSlice(asking);

        RGBuffer ordering = builder->ScheduleUnifiedScatter(
            frame, "History", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
            sceneRG.Meshes, scene->GetBatchRegistry(), /*materialDepthClass=*/{},
            /*materialColorClass=*/{}, /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{},
            scene->GetInstanceCount(), static_cast<uint32_t>(scene->GetMeshes().size()));
        EXPECT_TRUE(ordering.IsValid());
        frame.MarkOutput(ordering);
        frame.Execute();
        dev->WaitForIdle();
    };

    runFrame(/*siblingAsks=*/true);
    ASSERT_EQ(builder->IntrospectScatter().RenderedHistoryViews, 1u);
    ASSERT_EQ(builder->IntrospectScatter().RenderedHistoryRotations, 0u);

    runFrame(/*siblingAsks=*/false);
    EXPECT_EQ(builder->IntrospectScatter().RenderedHistoryViews, 1u)
        << "a sibling slice that does not ask must not retire the view's pair";
    EXPECT_EQ(builder->IntrospectScatter().RenderedHistoryRotations, 1u)
        << "the pair the asking slice bound is the one created last frame, rotated once — "
           "a recreated pair would have nothing to rotate";

    builder->Shutdown();
    dev->DestroyBuffer(visPhys);
}

// ---- Statistics that carry their frame (#2529) -----------------------------
//
// The scatter's per-slice statistics and the occlusion statistics are read
// back through one slot per app frame, stamped with that frame's number, and a
// read takes the newest frame the GPU has completed. These tests hold the GPU
// completion back on a real device to make "the previous frame is still
// running" deterministic.
#if defined(RENDERING_HAS_VULKAN)
namespace
{
// Reports the held token's timeline as completed no further than its value, so
// a submission past it reads as still running. Everything else is the real
// backend: the GPU work itself completes as usual.
class HeldCompletionDevice final : public VulkanDevice
{
  public:
    void HoldCompletionAt(const IDevice::GpuSyncToken& token)
    {
        m_HeldSemaphore = token.sem;
        m_HeldValue     = token.value;
        m_Holding       = true;
    }
    void ReleaseCompletion() { m_Holding = false; }

    bool GetTimelineSemaphoreValue(SemaphoreHandle semaphore, uint64_t& outValue) const override
    {
        if (!VulkanDevice::GetTimelineSemaphoreValue(semaphore, outValue))
            return false;
        if (m_Holding && semaphore == m_HeldSemaphore)
            outValue = std::min(outValue, m_HeldValue);
        return true;
    }

  private:
    SemaphoreHandle m_HeldSemaphore{};
    uint64_t        m_HeldValue = 0;
    bool            m_Holding   = false;
};

std::unique_ptr<HeldCompletionDevice> MakeHeldCompletionDevice()
{
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.enableDynamicRendering = true;
    dd.enableSwapchain = false;
    auto dev = std::make_unique<HeldCompletionDevice>();
    if (!dev->Initialize(dd))
        return nullptr;
    return dev;
}

// One view, one color slice, three instances of one mesh. Each frame chooses
// how many of them are visible, so a reading's passedCasters names its frame.
class StatsFrameHarness
{
  public:
    static constexpr uint32_t kViewId       = 1u;
    static constexpr uint32_t kSecondViewId = 2u;
    static constexpr uint32_t kInstances    = 3u;

    explicit StatsFrameHarness(HeldCompletionDevice& dev)
        : m_Dev(dev), m_Pools(&dev), m_Frame(&dev, &m_Pools.Persistent, &m_Pools.Transient, &m_Pools.Ring),
          m_SecondPools(&dev), m_SecondFrame(&dev, &m_SecondPools.Persistent, &m_SecondPools.Transient, &m_SecondPools.Ring)
    {
        GPUScene::SetCullingShaderLoader(&TestShaderLoader);
        GPUDrawStreamBuilder::SetShaderLoader(&TestShaderLoader);
        m_Scene = std::make_unique<GPUScene>(&dev);
        m_Builder = std::make_unique<GPUDrawStreamBuilder>(&dev);
    }

    ~StatsFrameHarness()
    {
        m_Dev.ReleaseCompletion();
        m_Dev.WaitForIdle();
        if (CascadeReadback.IsValid())
            m_Dev.DestroyBuffer(CascadeReadback);
        if (m_Visibility.IsValid())
            m_Dev.DestroyBuffer(m_Visibility);
    }

    bool Initialize()
    {
        if (!m_Scene->Initialize(256u, 32u) || !m_Builder->Initialize()
            || !m_Builder->GetOrCreateScatterPipeline().IsValid())
            return false;
        GPUMesh mesh{};
        mesh.indexCount        = 3u;
        mesh.vertexCount       = 3u;
        mesh.lodCount          = 1u;
        mesh.boundingRadius    = 1.0f;
        mesh.lodIndexCount[0]  = 3u;
        mesh.lodIndexOffset[0] = 0u;
        const uint32_t meshIndex = m_Scene->AddMesh(mesh);
        for (uint32_t instance = 0; instance < kInstances; ++instance)
        {
            GPUInstance row{};
            row.materialIndex  = 0u;
            row.meshIndex      = meshIndex;
            row.boundingRadius = 1.0f;
            const uint32_t index = m_Scene->AddInstance(row);
            if (instance == 0u)
            {
                m_FirstInstance      = row;
                m_FirstInstanceIndex = index;
            }
        }
        m_Scene->FlushGPUBuffers();
        BufferDesc visibility;
        visibility.size        = kInstances * sizeof(uint32_t);
        visibility.usage       = static_cast<uint32_t>(BufferUsage::Storage);
        visibility.memoryUsage = BufferMemoryUsage::Upload;
        m_Visibility   = m_Dev.CreateBuffer(visibility);
        return m_Visibility.IsValid();
    }

    // One app frame in which the first `visible` instances are visible. The
    // frame's GPU work completes inside this call; only the device's report
    // of it can be held. With `seam`, the first instance changes material after
    // the scatter took its registry snapshot, a material no batch had, so the
    // recorded dispatch finds no row for it: one table miss, the snapshot seam.
    bool RunFrame(uint32_t visible, bool seam = false, bool cascades = false, uint32_t mask = 0u,
                  GPUDrawStreamBuilder::CascadeScatter mode = GPUDrawStreamBuilder::CascadeScatter::Deferred)
    {
        SetVisible(visible);
        m_Builder->BeginArenaFrame();
        m_Scene->FlushGPUBuffers();
        const RGBuffer ordering = ScheduleViewScatter(m_Frame, m_FrameIndex++, kViewId, cascades);
        if (mask)
        {
            const GameEngine::Memory::AllocationCountScope count(GameEngine::Memory::CountWindow::ThisThread);
            m_Builder->LimitCascadeScatters(m_Frame, kViewId, mask, mode);
            LimitAllocations = count.Count();
        }
        if (!ordering.IsValid())
            return false;
        if (seam)
        {
            ++m_FirstInstance.materialIndex;
            m_Scene->UpdateInstance(m_FirstInstanceIndex, m_FirstInstance);
            m_Scene->FlushGPUBuffers();
        }
        if (CascadeReadback.IsValid())
            ReadCascadeCounts(ordering);
        Submit(m_Frame, ordering);
        m_Dev.WaitForIdle();
        return true;
    }

    // What the second frame stream of RunTwoStreamFrame does after it declares its scatter.
    enum class SecondStream
    {
        Held,      // submits; the device reports its submission as still running
        Abandoned, // never submits, as an editor window frame that returns before Execute
    };

    // One app frame with two frame streams: the first frame opens the stats slot with view
    // kViewId, then a second frame copies view kSecondViewId into the same slot.
    bool RunTwoStreamFrame(uint32_t visible, SecondStream secondStream)
    {
        SetVisible(visible);
        m_Builder->BeginArenaFrame();
        m_Scene->FlushGPUBuffers();
        const RGBuffer first = ScheduleViewScatter(m_Frame, m_FrameIndex++, kViewId);
        if (!first.IsValid())
            return false;
        Submit(m_Frame, first);
        const RGBuffer second = ScheduleViewScatter(m_SecondFrame, m_SecondFrameIndex++, kSecondViewId);
        if (!second.IsValid())
            return false;
        if (secondStream == SecondStream::Held)
        {
            Submit(m_SecondFrame, second);
            const IDevice::GpuSyncToken submitted = m_SecondFrame.SubmissionToken();
            m_Dev.HoldCompletionAt({submitted.sem, submitted.value - 1u});
        }
        m_Dev.WaitForIdle();
        return true;
    }

    BufferHandle CascadeReadback{};
    uint64_t LimitAllocations = 0;
    uint64_t RecordAllocations = 0;

    GPUDrawStreamBuilder& Builder() { return *m_Builder; }
    // The token of the newest frame's submission; holding it reads every later frame as running.
    IDevice::GpuSyncToken SubmissionToken() const { return m_Frame.SubmissionToken(); }

    // The reading's (frame, passedCasters) of the view's color slice, or nullopt when it has none.
    std::optional<std::pair<uint64_t, uint32_t>> Reading(uint32_t viewId = kViewId) const
    {
        for (const auto& s : m_Builder->GetShadowArcStats())
            if (s.viewId == viewId && s.cascadeIndex == GPUDrawStreamBuilder::kCascadeIndexNone)
                return std::pair(s.frame, s.passedCasters);
        return std::nullopt;
    }

  private:
    void SetVisible(uint32_t visible)
    {
        std::vector<uint32_t> bits(kInstances, 0u);
        for (uint32_t i = 0; i < visible; ++i)
            bits[i] = 1u;
        m_Dev.UpdateBuffer(m_Visibility, 0, bits.size() * sizeof(uint32_t), bits.data());
    }

    RGBuffer ScheduleViewScatter(RGFrame& frame, uint64_t frameIndex, uint32_t viewId, bool cascades = false)
    {
        frame.BeginFrame(frameIndex);
        RGBuffer vis = frame.ImportExternalBuffer("Vis", m_Visibility);
        const GPUScene::GPUSceneFrameRG sceneRG = m_Scene->ImportFrameResources(frame);
        GPUDrawStreamBuilder::SliceRegistration s{};
        s.viewId = viewId;
        s.table  = GPUDrawStreamBuilder::SliceTable::Color;
        m_Builder->RegisterSlice(s);
        const uint8_t depthClass[] = {static_cast<uint8_t>(MaterialDepthClass::EligibleSingleSided)};
        if (cascades)
        {
            s.table = GPUDrawStreamBuilder::SliceTable::Shadow;
            s.splitsCasterClasses = true;
            for (uint8_t c = 0; c < 2; ++c)
            {
                s.cascadeIndex = c;
                m_Builder->RegisterSlice(s);
            }
        }
        const std::span<const uint8_t> classes = cascades ? std::span<const uint8_t>(depthClass) : std::span<const uint8_t>{};
        return m_Builder->ScheduleUnifiedScatter(
            frame, "StatsFrame", /*rgPassPhase=*/0, vis, sceneRG.Instances, sceneRG.ScatterHot, sceneRG.FarSpheres,
            sceneRG.Meshes, m_Scene->GetBatchRegistry(), classes,
            /*materialColorClass=*/{}, /*meshPoolOrdered=*/{}, /*orderedToGroup=*/{}, kInstances,
            static_cast<uint32_t>(m_Scene->GetMeshes().size()));
    }

    void ReadCascadeCounts(RGBuffer ordering)
    {
        const auto range = m_Builder->FindBatchDrawRange(kViewId, 1u,
            GPUDrawStreamBuilder::kSharedDepthSingleSidedSentinel, 0u, GPUDrawStreamBuilder::SlicePhase::A);
        ASSERT_TRUE(range.even.IsPresent() && range.evenStatic.IsPresent() && range.evenDynamic.IsPresent());
        GameEngine::Testing::CopyCascadeCommandCounts(m_Frame, ordering, range, CascadeReadback);
    }

    void Submit(RGFrame& frame, RGBuffer ordering)
    {
        frame.MarkOutput(ordering);
        const GameEngine::Memory::AllocationCountScope record(GameEngine::Memory::CountWindow::Process);
        frame.Execute();
        RecordAllocations = record.Count();
        m_Builder->OnFrameSubmitted(frame, frame.SubmissionToken());
    }

    HeldCompletionDevice&                 m_Dev;
    FramePools                            m_Pools;
    RGFrame                               m_Frame;
    FramePools                            m_SecondPools;
    RGFrame                               m_SecondFrame;
    std::unique_ptr<GPUScene>             m_Scene;
    std::unique_ptr<GPUDrawStreamBuilder> m_Builder;
    BufferHandle                          m_Visibility{};
    uint64_t                              m_FrameIndex = 0;
    uint64_t                              m_SecondFrameIndex = 0;
    GPUInstance                           m_FirstInstance{};
    uint32_t                              m_FirstInstanceIndex = 0;
};

// One harness frame whose elision inputs carry `contentEpoch`. Elision stays off, so the frame
// dispatches and writes a reading. Appends the frame's submission to `submissions`.
bool RunFrameWithContentEpoch(StatsFrameHarness& harness, std::vector<IDevice::GpuSyncToken>& submissions,
                              uint64_t contentEpoch)
{
    ElisionFrameContext context{};
    context.ContentEpoch = contentEpoch;
    harness.Builder().SetElisionFrameContext(context);
    const bool ran = harness.RunFrame(1u);
    submissions.push_back(harness.SubmissionToken());
    return ran;
}

// The frame that the harness's newest reading describes; 0 when there is no reading.
uint64_t ReadingFrame(const StatsFrameHarness& harness)
{
    return harness.Reading().value_or(std::pair<uint64_t, uint32_t>(0u, 0u)).first;
}

void ExpectCascadeDraw(StatsFrameHarness& harness, HeldCompletionDevice& device, const ElisionFrameContext& context,
                       bool full, uint32_t classCopies)
{
    harness.Builder().SetElisionFrameContext(context);
    ASSERT_TRUE(harness.RunFrame(3u, false, true, full ? 1u << 1 : 0u,
                                 GPUDrawStreamBuilder::CascadeScatter::HeadsOnly));
    if (full)
        EXPECT_EQ(harness.LimitAllocations, 0u);
    const auto counts = GameEngine::Testing::CascadeCommandCounts::Read(device, harness.CascadeReadback);
    ASSERT_TRUE(counts);
    EXPECT_EQ(counts->Heads, 3u);
    EXPECT_EQ(counts->Static + counts->Dynamic, classCopies);
}
} // namespace

TEST(RGGpuDriven, AFullCascadeSkipsOnlyClassCopiesAndRestoresThemOnTheNextSplit)
{
    auto dev = MakeHeldCompletionDevice();
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    StatsFrameHarness h(*dev);
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!h.Initialize())
        GTEST_SKIP() << kHarnessNotInitialized;
    h.CascadeReadback = dev->CreateReadbackBuffer(sizeof(GameEngine::Testing::CascadeCommandCounts), "CascadeCounts");
    ASSERT_TRUE(h.CascadeReadback.IsValid());
    ElisionFrameContext context{};
    context.AllowElision = true;
    ExpectCascadeDraw(h, *dev, context, false, 3u);
    ++context.VisibilityWriteEpoch;
    ExpectCascadeDraw(h, *dev, context, true, 0u);
    ExpectCascadeDraw(h, *dev, context, true, 0u);
    ExpectCascadeDraw(h, *dev, context, false, 3u);

    // Once the inputs settle, the whole scatter must still be skippable. A
    // switch back to split draws then consumes the retained class records.
    ++context.VisibilityWriteEpoch;
    ExpectCascadeDraw(h, *dev, context, true, 0u);
    for (int i = 0; i < 6; ++i)
        ASSERT_TRUE(h.RunFrame(3u, false, true, 1u << 1, GPUDrawStreamBuilder::CascadeScatter::HeadsOnly));
    const uint64_t skipped = h.Builder().GetElisionStats().Skipped;
    EXPECT_GT(skipped, 0u);
    ExpectCascadeDraw(h, *dev, context, false, 3u);
    EXPECT_EQ(h.Builder().GetElisionStats().Skipped, skipped + 1u);
}

TEST(RGGpuDriven, ADeferredCascadeLeavesItsNeighborAndColorIntactAndScattersAgainOnReturn)
{
    auto dev = MakeHeldCompletionDevice();
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    StatsFrameHarness h(*dev);
    ASSERT_TRUE(ScatterPackagesLoad());
    if (!h.Initialize())
        GTEST_SKIP() << kHarnessNotInitialized;

    ElisionFrameContext context{};
    context.AllowElision = true;
    h.Builder().SetElisionFrameContext(context);
    const auto counts = [&]()
    {
        std::array<uint32_t, 3> passed{~0u, ~0u, ~0u};
        for (const auto& row : h.Builder().GetShadowArcStats())
        {
            if (row.viewId != StatsFrameHarness::kViewId)
                continue;
            if (row.cascadeIndex < 2u)
                passed[row.cascadeIndex] = row.passedCasters;
            else if (row.cascadeIndex == GPUDrawStreamBuilder::kCascadeIndexNone)
                passed[2] = row.passedCasters;
        }
        return passed;
    };

    // Each BeginArenaFrame reads the preceding submission. Defer as identical inputs settle.
    const std::array<uint32_t, 3> all{3u, 3u, 3u};
    ASSERT_TRUE(h.RunFrame(3u, false, true));
    ASSERT_TRUE(h.RunFrame(3u, false, true));
    EXPECT_EQ(counts(), all);
    // Execute also counts device and driver work. Report both frames and check the
    // deferral itself separately after the first call grows its list.
    RecordProperty("RecordAllocationsAllSlices", static_cast<int>(h.RecordAllocations));
    ASSERT_TRUE(h.RunFrame(3u, false, true, 1u << 1));
    ASSERT_TRUE(h.RunFrame(3u, false, true, 1u << 1));
    EXPECT_EQ(h.LimitAllocations, 0u);
    RecordProperty("RecordAllocationsWithDeferral", static_cast<int>(h.RecordAllocations));
    RecordProperty("WarmDeferralAllocations", static_cast<int>(h.LimitAllocations));
    for (const auto& row : h.Builder().GetShadowArcStats())
    {
        if (row.viewId == StatsFrameHarness::kViewId)
            EXPECT_EQ(row.deferred, row.cascadeIndex == 1u);
    }
    ASSERT_TRUE(h.RunFrame(3u, false, true));
    EXPECT_EQ(counts(), (std::array<uint32_t, 3>{3u, 0u, 3u}));
    // The depth walk may skip a genuinely empty slice. Deferral measured no visibility.
    const auto survivors = [&](uint8_t cascade)
    {
        return h.Builder().PreviousFrameShadowSurvivors(StatsFrameHarness::kViewId, cascade,
                                                        GPUDrawStreamBuilder::SlicePhase::A);
    };
    EXPECT_EQ(survivors(0u), 3u);
    EXPECT_EQ(survivors(1u), GPUDrawStreamBuilder::kShadowSurvivorsUnknown);
    ASSERT_TRUE(h.RunFrame(3u, false, true));
    EXPECT_EQ(counts(), all);
    EXPECT_EQ(survivors(1u), 3u);
}

// The frame number a reading carries is the builder's BeginArenaFrame count of
// the frame that wrote it: the first RunFrame is frame 1.
TEST(RGGpuDriven, AReadWhileThePreviousFrameRunsReturnsTheNewestCompleteFrame)
{
    auto dev = MakeHeldCompletionDevice();
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    {
        StatsFrameHarness h(*dev);
        ASSERT_TRUE(ScatterPackagesLoad());
        if (!h.Initialize())
            GTEST_SKIP() << kHarnessNotInitialized;

        ASSERT_TRUE(h.RunFrame(1u));
        ASSERT_TRUE(h.RunFrame(2u)); // its BeginArenaFrame reads frame 1
        ASSERT_EQ(h.Reading(), std::optional(std::pair<uint64_t, uint32_t>(1u, 1u)));

        // Frame 2 has run on the GPU, but the device reports it still running.
        dev->HoldCompletionAt(h.SubmissionToken());
        ASSERT_TRUE(h.RunFrame(3u));
        EXPECT_EQ(h.Reading(), std::optional(std::pair<uint64_t, uint32_t>(2u, 2u)))
            << "frame 2 completed before the hold, so it is the newest complete frame";
        h.Builder().BeginArenaFrame();
        EXPECT_EQ(h.Reading(), std::optional(std::pair<uint64_t, uint32_t>(2u, 2u)))
            << "while frame 3 runs, the read must return frame 2 with frame 2's counts, "
               "not nothing and not frame 3's counts";
        EXPECT_EQ(h.Builder().PreviousFrameShadowSurvivors(StatsFrameHarness::kViewId,
                                                           GPUDrawStreamBuilder::kCascadeIndexNone,
                                                           GPUDrawStreamBuilder::SlicePhase::A),
                  GPUDrawStreamBuilder::kShadowSurvivorsUnknown)
            << "the shadow early-out reads only the previous frame; an older reading is unknown";

        dev->ReleaseCompletion();
        h.Builder().BeginArenaFrame();
        EXPECT_EQ(h.Reading(), std::optional(std::pair<uint64_t, uint32_t>(3u, 3u)));
    }
    dev->Shutdown();
}

// Several frames complete between two reads: the read takes the newest, and a
// read that finds nothing newer keeps it.
TEST(RGGpuDriven, AStaleFrameNeverReplacesANewerReading)
{
    auto dev = MakeHeldCompletionDevice();
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    {
        StatsFrameHarness h(*dev);
        ASSERT_TRUE(ScatterPackagesLoad());
        if (!h.Initialize())
            GTEST_SKIP() << kHarnessNotInitialized;

        ASSERT_TRUE(h.RunFrame(1u));
        dev->HoldCompletionAt(h.SubmissionToken());
        ASSERT_TRUE(h.RunFrame(3u)); // frame 2
        ASSERT_TRUE(h.RunFrame(2u)); // frame 3
        EXPECT_EQ(h.Reading(), std::optional(std::pair<uint64_t, uint32_t>(1u, 1u)));

        dev->ReleaseCompletion();
        h.Builder().BeginArenaFrame();
        EXPECT_EQ(h.Reading(), std::optional(std::pair<uint64_t, uint32_t>(3u, 2u)))
            << "frames 2 and 3 completed together: the reading is frame 3, not the older frame 2";
        h.Builder().BeginArenaFrame();
        EXPECT_EQ(h.Reading(), std::optional(std::pair<uint64_t, uint32_t>(3u, 2u)))
            << "a read with no newer complete frame keeps the newest reading";
    }
    dev->Shutdown();
}

// Two frame streams copy into one app frame's stats slot. The slot is read only once both
// submissions have completed, so a reading never names a frame whose second copy may not have run.
TEST(RGGpuDriven, AStatsSlotWaitsForEveryFrameStreamThatCopiedIntoIt)
{
    auto dev = MakeHeldCompletionDevice();
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    {
        StatsFrameHarness h(*dev);
        ASSERT_TRUE(ScatterPackagesLoad());
        if (!h.Initialize())
            GTEST_SKIP() << kHarnessNotInitialized;
        using Reading = std::optional<std::pair<uint64_t, uint32_t>>;

        ASSERT_TRUE(h.RunFrame(1u));
        // Frame 2; its BeginArenaFrame reads frame 1.
        ASSERT_TRUE(h.RunTwoStreamFrame(2u, StatsFrameHarness::SecondStream::Held));
        ASSERT_EQ(h.Reading(), Reading(std::pair<uint64_t, uint32_t>(1u, 1u)));

        h.Builder().BeginArenaFrame();
        EXPECT_EQ(h.Reading(), Reading(std::pair<uint64_t, uint32_t>(1u, 1u)))
            << "the first stream completed, but the second stream's copy into the same slot reads "
               "as running: frame 2 must not be read";
        EXPECT_EQ(h.Reading(StatsFrameHarness::kSecondViewId), std::nullopt);

        dev->ReleaseCompletion();
        h.Builder().BeginArenaFrame();
        EXPECT_EQ(h.Reading(), Reading(std::pair<uint64_t, uint32_t>(2u, 2u)));
        EXPECT_EQ(h.Reading(StatsFrameHarness::kSecondViewId), Reading(std::pair<uint64_t, uint32_t>(2u, 2u)))
            << "once both submissions complete, the second stream's slice is read";
    }
    dev->Shutdown();
}

// A second frame stream copies into the slot and then never submits. Its copy never ran, so the
// slot is dropped, and the next frame's reading still arrives: no reader waits on the dead stream.
TEST(RGGpuDriven, AFrameStreamThatCopiedAndNeverSubmittedDropsTheSlot)
{
    auto dev = MakeHeldCompletionDevice();
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    {
        StatsFrameHarness h(*dev);
        ASSERT_TRUE(ScatterPackagesLoad());
        if (!h.Initialize())
            GTEST_SKIP() << kHarnessNotInitialized;
        using Reading = std::optional<std::pair<uint64_t, uint32_t>>;

        ASSERT_TRUE(h.RunFrame(1u));
        ASSERT_TRUE(h.RunTwoStreamFrame(2u, StatsFrameHarness::SecondStream::Abandoned)); // frame 2
        h.Builder().BeginArenaFrame();
        EXPECT_EQ(h.Reading(), Reading(std::pair<uint64_t, uint32_t>(1u, 1u)))
            << "the second stream's copy into frame 2's slot never ran: frame 2 must not be read";
        EXPECT_EQ(h.Reading(StatsFrameHarness::kSecondViewId), std::nullopt);

        ASSERT_TRUE(h.RunFrame(3u)); // frame 4
        h.Builder().BeginArenaFrame();
        EXPECT_EQ(h.Reading(), Reading(std::pair<uint64_t, uint32_t>(4u, 3u)));
    }
    dev->Shutdown();
}

// The snapshot-seam warning fires once per run of frames with tripwire hits. A
// frame in which no newer frame completed keeps the reading and its tripwire,
// so the latch stays set across the gap and the warning does not repeat.
TEST(RGGpuDriven, AGapInCompletionDoesNotRepeatTheSeamWarning)
{
    auto dev = MakeHeldCompletionDevice();
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* sinkPtr = sink.get();
    auto seamWarnings = std::make_shared<std::atomic<int>>(0);
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [seamWarnings](const Logger::LogMessage& message)
        {
            if (message.Message.find("scatter snapshot seam") != std::string::npos)
                seamWarnings->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));
    {
        StatsFrameHarness h(*dev);
        ASSERT_TRUE(ScatterPackagesLoad());
        if (!h.Initialize())
            GTEST_SKIP() << kHarnessNotInitialized;

        ASSERT_TRUE(h.RunFrame(1u));
        ASSERT_TRUE(h.RunFrame(1u, /*seam=*/true)); // frame 2: a table miss
        const IDevice::GpuSyncToken frameTwo = h.SubmissionToken();
        ASSERT_TRUE(h.RunFrame(1u, /*seam=*/true)); // frame 3: a miss again; reads frame 2
        Logger::Log::Flush();
        ASSERT_EQ(seamWarnings->load(), 1) << "frame 2's miss must warn once, or this proves nothing";
        ASSERT_NE(h.Builder().ReadScatterStats().tableMisses, 0u);

        // Frame 3 has run, but reads as running: this frame completes nothing.
        dev->HoldCompletionAt(frameTwo);
        h.Builder().BeginArenaFrame();
        dev->ReleaseCompletion();
        h.Builder().BeginArenaFrame(); // reads frame 3, which missed too
        Logger::Log::Flush();
        EXPECT_EQ(h.Reading().value_or(std::pair<uint64_t, uint32_t>(0u, 0u)).first, 3u);
        ASSERT_NE(h.Builder().ReadScatterStats().tableMisses, 0u) << "frame 3 must miss too, or this proves nothing";
        EXPECT_EQ(seamWarnings->load(), 1)
            << "a frame that completed nothing must not re-arm the latch between two missing frames";

        // A clean frame completes and re-arms the latch; the next missing frame warns again.
        ASSERT_TRUE(h.RunFrame(1u));                // frame 6: clean
        ASSERT_TRUE(h.RunFrame(1u, /*seam=*/true)); // frame 7: a miss; reads frame 6
        h.Builder().BeginArenaFrame();              // reads frame 7
        Logger::Log::Flush();
        EXPECT_EQ(seamWarnings->load(), 2) << "a clean completed frame must re-arm the latch";
    }
    sinkPtr->UnregisterCallback(callbackId);
    dev->Shutdown();
}

// Under a GPU-bound frame pace, each reading arrives two or more frames after the frame that wrote it.
// The crossfade census takes every newer reading, with the recompute count of that frame, so a scene
// whose inputs settled after its last reading of the previous frame can still let the scatter go idle.
TEST(RGGpuDriven, AReadingThatArrivesLateStillRefreshesTheCrossfadeCensus)
{
    auto dev = MakeHeldCompletionDevice();
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    {
        StatsFrameHarness h(*dev);
        ASSERT_TRUE(ScatterPackagesLoad());
        if (!h.Initialize())
            GTEST_SKIP() << kHarnessNotInitialized;
        GPUDrawStreamBuilder& builder = h.Builder();
        std::vector<IDevice::GpuSyncToken> submissions; // [k - 1] is frame k's submission

        // Frames 1 and 2 complete at once. The content changes in frames 1, 2 and 3; from
        // frame 3 on, the device reports each frame complete two frames late.
        ASSERT_TRUE(RunFrameWithContentEpoch(h, submissions, 1u));
        ASSERT_TRUE(RunFrameWithContentEpoch(h, submissions, 2u)); // reads frame 1
        dev->HoldCompletionAt(submissions[0]);
        ASSERT_TRUE(RunFrameWithContentEpoch(h, submissions, 3u)); // reads nothing newer
        dev->HoldCompletionAt(submissions[1]);
        ASSERT_TRUE(RunFrameWithContentEpoch(h, submissions, 3u)); // frame 4 reads frame 2
        ASSERT_EQ(ReadingFrame(h), 2u) << "the reading must be two frames late, or this proves nothing";
        const GPUDrawStreamBuilder::LiveTailObservation beforeTheLastChange = builder.GetLiveTailObservation();
        EXPECT_NE(beforeTheLastChange.recomputeCount, builder.GetScatterRecomputeCount())
            << "frame 3 recomputed after frame 2: a reading of frame 2 cannot show that no fade started";

        for (uint64_t frame = 5u; frame <= 8u; ++frame)
        {
            dev->HoldCompletionAt(submissions[frame - 3u]);
            ASSERT_TRUE(RunFrameWithContentEpoch(h, submissions, 3u));
            ASSERT_EQ(ReadingFrame(h), frame - 2u) << "the reading must be two frames late, or this proves nothing";
        }
        const GPUDrawStreamBuilder::LiveTailObservation settled = builder.GetLiveTailObservation();
        EXPECT_TRUE(settled.valid);
        EXPECT_EQ(settled.tailRecords, 0u);
        EXPECT_EQ(settled.recomputeCount, builder.GetScatterRecomputeCount())
            << "the readings of frames 3 to 6 describe every recompute; a census that waits for a "
               "reading of the previous frame keeps an older stamp, and the scatter never goes idle";
    }
    dev->Shutdown();
}

namespace
{
// One culling frame with an HZB view, its phase-B dispatch and a reader of the
// visibility, executed and completed on the GPU. Returns the passes it declared.
size_t RunOcclusionFrame(IDevice& dev, RGFrame& frame, GPUCullingPipeline& pipeline, GPUScene& scene,
                         TextureHandle hzbTex, uint64_t frameIndex, std::string* names = nullptr)
{
    frame.BeginFrame(frameIndex);
    const RGTexture hzb = frame.ImportExternalTexture("Test.HZB", hzbTex, ResourceState::Common,
                                                      TextureFormat::R32_FLOAT, 1u, 1u);
    pipeline.BeginFrame(&frame, &scene);
    ViewCullingInput v = MakeView(/*viewId=*/9, /*instances=*/8);
    v.reserveOcclusionSlice = true;
    pipeline.SubmitView(v);
    pipeline.EndFrame();
    pipeline.ScheduleOcclusionCullPass(frame, &scene, 9, hzb, /*hzbMipCount=*/1u);
    BufferDesc bd;
    bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    RGBuffer out = frame.CreateBuffer("Out", bd);
    frame.AddComputePass("Reader", 0,
                         [&](RGPassBuilder& p)
                         {
                             p.Read(pipeline.GetVisibilityRG());
                             p.Write(out);
                         },
                         [](RGContext&) {});
    frame.MarkOutput(out);
    const size_t passes = frame.Graph().PassCount();
    if (names)
        *names = RGQuery::DeclaredNames(frame.Graph(), RGQuery::Family{"GPUCulling"});
    frame.Execute();
    pipeline.OnFrameSubmitted(frame, frame.SubmissionToken());
    dev.WaitForIdle();
    return passes;
}

TextureHandle MakeStandInHzb(IDevice& dev)
{
    TextureDesc htd{};
    htd.width = htd.height = htd.depth = 1u;
    htd.mipLevels = htd.arrayLayers = htd.sampleCount = 1u;
    htd.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    htd.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    htd.debugName = "Test.HZB";
    return dev.CreateTexture(htd);
}
} // namespace

// The occlusion statistics use the same slots: a reading names the culling
// frame that wrote it and is absent while that frame still runs.
TEST(RGGpuDriven, OcclusionStatsCarryTheFrameThatWroteThem)
{
    ASSERT_TRUE(PackagesLoad({"Shaders/frustum_culling.shaderpkg",
                              "Shaders/hzb_culling.shaderpkg"}));
    auto dev = MakeHeldCompletionDevice();
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    {
        GPUScene::SetCullingShaderLoader(&TestShaderLoader);
        GPUCullingPipeline::SetHzbCullingShaderLoader(&TestShaderLoader);
        auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
        auto pipeline = GPUCullingFactory::CreateBalanced(dev.get());
        FramePools pools(dev.get());
        RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        const TextureHandle hzbTex = MakeStandInHzb(*dev);

        EXPECT_FALSE(pipeline->ReadOcclusionStats().valid) << "the first read starts the copies";
        RunOcclusionFrame(*dev, frame, *pipeline, *scene, hzbTex, 0);

        const IDevice::GpuSyncToken written = frame.SubmissionToken();
        dev->HoldCompletionAt({written.sem, written.value - 1u});
        frame.BeginFrame(1);
        pipeline->BeginFrame(&frame, scene.get());
        EXPECT_FALSE(pipeline->ReadOcclusionStats().valid)
            << "the frame that wrote the stats still reads as running";

        dev->ReleaseCompletion();
        const auto reading = pipeline->ReadOcclusionStats();
        EXPECT_TRUE(reading.valid);
        EXPECT_EQ(reading.frame, 1u) << "the first culling BeginFrame is frame 1";
        EXPECT_EQ(pipeline->ReadOcclusionStats().frame, 1u) << "a read with nothing newer keeps the reading";

        dev->WaitForIdle();
        dev->DestroyTexture(hzbTex);
    }
    dev->Shutdown();
}

// The first read enables both the counter reset and the copy from phase B.
TEST(RGGpuDriven, OcclusionStatsCopyOnlyAfterTheFirstRead)
{
    ASSERT_TRUE(PackagesLoad({"Shaders/frustum_culling.shaderpkg",
                              "Shaders/hzb_culling.shaderpkg"}));
    auto dev = MakeHeldCompletionDevice();
    if (!dev)
        GTEST_SKIP() << "no headless device available";
    {
        GPUScene::SetCullingShaderLoader(&TestShaderLoader);
        GPUCullingPipeline::SetHzbCullingShaderLoader(&TestShaderLoader);
        auto scene = GPUSceneFactory::CreateSmallScene(dev.get());
        auto pipeline = GPUCullingFactory::CreateBalanced(dev.get());
        FramePools pools(dev.get());
        RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        const TextureHandle hzbTex = MakeStandInHzb(*dev);

        const auto hasStatsReset = [&frame]()
        {
            const RGGraph& graph = frame.Graph();
            const RGPassId phaseB = RGQuery::FindDeclared(graph, RGQuery::Exact{"GPUCulling.View9.C253"});
            EXPECT_NE(phaseB, kInvalidId);
            for (const RGAccessRecord& access : graph.Accesses())
                if (access.Pass == phaseB && access.Access == RGAccess::CopyDst)
                    return true;
            return false;
        };
        std::string unreadNames;
        std::string readNames;
        // The first frame also declares the one-time first touch of prevVisible.
        RunOcclusionFrame(*dev, frame, *pipeline, *scene, hzbTex, 0);
        const size_t unread = RunOcclusionFrame(*dev, frame, *pipeline, *scene, hzbTex, 1, &unreadNames);
        EXPECT_FALSE(hasStatsReset());
        EXPECT_FALSE(pipeline->ReadOcclusionStats().valid) << "no slot opened before the first read";
        const size_t read = RunOcclusionFrame(*dev, frame, *pipeline, *scene, hzbTex, 2, &readNames);
        EXPECT_TRUE(hasStatsReset());
        EXPECT_EQ(read, unread + 1u)
            << "the phase-B frame adds exactly its stats copy once a reader exists, and none before. "
            << "Without a reader: " << unreadNames << ". With one: " << readNames;

        dev->DestroyTexture(hzbTex);
    }
    dev->Shutdown();
}

namespace
{
TextureHandle MakeStandInHzbSized(IDevice& device, uint32_t width, uint32_t height, uint32_t mipLevels,
                                  const char* debugName)
{
    TextureDesc desc{};
    desc.width = width;
    desc.height = height;
    desc.depth = 1u;
    desc.mipLevels = mipLevels;
    desc.arrayLayers = 1u;
    desc.sampleCount = 1u;
    desc.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    desc.debugName = debugName;
    return device.CreateTexture(desc);
}

struct ElidedOcclusionStepResult
{
    bool CullElided = false;
    bool WillRunPhaseB = false;
    bool PhaseADeclared = false;
    bool PhaseBDeclared = false;
    uint64_t VisibilityWriteEpoch = 0;
    uint64_t SkippedCount = 0;
    // The accesses that the barriers of phase B open for the visibility history (RGAccessMask).
    uint32_t PhaseBHistoryAccess = RGAccessMask::None;
    // The instances set in the visibility slice of phase B, with OcclusionStepOptions::SliceReadback.
    std::optional<uint32_t> PhaseBVisible;
};

struct OcclusionStepOptions
{
    bool SchedulePhaseB = true;
    // The frustum planes reject every instance, as when the camera looks away from the scene.
    bool LooksAway = false;
    // When valid, the step copies the phase-B slice into it: one uint32_t for each instance of the scene.
    BufferHandle SliceReadback{};
};

// The accesses (RGAccessMask) that the barriers in front of the pass `passName` open for `resourceName`.
uint32_t BarrierAccessBefore(const RGGraph& graph, std::string_view passName, std::string_view resourceName)
{
    uint32_t access = RGAccessMask::None;
    for (const RGBarrierBatch& batch : graph.BarrierBatches())
    {
        if (batch.Pass == kInvalidId || graph.PassName(batch.Pass) != passName)
            continue;
        for (uint32_t index = batch.First; index < batch.First + batch.Count; ++index)
            if (graph.ResourceName(graph.Barriers()[index].Resource) == resourceName)
                access |= graph.Barriers()[index].DstAccess;
    }
    return access;
}

ElidedOcclusionStepResult RunElidedOcclusionStep(IDevice& device, RGFrame& frame, GPUCullingPipeline& pipeline,
                                                 GPUScene& scene, TextureHandle hzbTexture, uint32_t mipLevels,
                                                 uint64_t frameIndex, const OcclusionStepOptions& options = {})
{
    frame.BeginFrame(frameIndex);
    const RGTexture hzb = frame.ImportExternalTexture("Test.HZB", hzbTexture, ResourceState::Common,
                                                      TextureFormat::R32_FLOAT, mipLevels, 1u);
    ElisionFrameContext elisionContext{};
    elisionContext.AllowElision = true;
    pipeline.SetElisionFrameContext(elisionContext);

    pipeline.BeginFrame(&frame, &scene);
    ViewCullingInput view = MakeView(/*viewId=*/9, scene.GetInstanceCount());
    view.reserveOcclusionSlice = true;
    if (options.LooksAway)
        view.frustumPlanes[0] = Vector4(0.0f, 0.0f, 0.0f, -1.0e6f);
    pipeline.SubmitView(view);
    pipeline.EndFrame();

    ElidedOcclusionStepResult result{};
    if (options.SchedulePhaseB)
    {
        result.WillRunPhaseB = pipeline.WillRunOcclusionCullPass(frame, 9, hzb, mipLevels);
        pipeline.ScheduleOcclusionCullPass(frame, &scene, 9, hzb, mipLevels);
    }

    BufferDesc bufferDesc{};
    bufferDesc.size = 256;
    bufferDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    const RGBuffer out = frame.CreateBuffer("Out", bufferDesc);
    frame.AddComputePass("Reader", 0,
                         [&pipeline, out](RGPassBuilder& builder)
                         {
                             builder.Read(pipeline.GetVisibilityRG());
                             builder.Write(out);
                         },
                         [](RGContext&) {});
    frame.MarkOutput(out);

    ViewVisibilityRange phaseBSlice{};
    for (const ViewVisibilityRange& range : pipeline.GetViewVisibilityRanges())
        if (range.viewId == view.viewId && range.slicePhase == 1u)
            phaseBSlice = range;
    if (options.SliceReadback.IsValid())
    {
        const RGBuffer visibility = pipeline.GetVisibilityRG();
        const RGBuffer readback = frame.ImportExternalBuffer("PhaseBSliceReadback", options.SliceReadback);
        frame.AddPass(
            "PhaseBSliceReadback", 0,
            [visibility, readback](RGPassBuilder& builder)
            {
                builder.Read(visibility, RGBufferRead::CopySrc);
                builder.Write(readback, RGBufferWrite::CopyDst);
            },
            [visibility, readback, phaseBSlice](RGContext& context)
            {
                context.Cmd->CopyBuffer(context.GetBuffer(visibility), context.GetBuffer(readback),
                                        phaseBSlice.visibilityCount * sizeof(uint32_t),
                                        phaseBSlice.visibilityOffset * sizeof(uint32_t), 0);
            });
        frame.MarkOutput(readback);
    }

    result.CullElided = pipeline.WasElidedThisFrame();
    result.PhaseADeclared = RGQuery::CountDeclared(frame.Graph(), RGQuery::Exact{"GPUCulling.View9.C252"}) == 1u;
    result.PhaseBDeclared = RGQuery::CountDeclared(frame.Graph(), RGQuery::Exact{"GPUCulling.View9.C253"}) == 1u;
    result.VisibilityWriteEpoch = pipeline.GetVisibilityWriteEpoch();
    result.SkippedCount = pipeline.GetElisionStats().Skipped;

    frame.Execute();
    result.PhaseBHistoryAccess =
        BarrierAccessBefore(frame.Graph(), "GPUCulling.View9.C253", "GPUCulling.PrevVisible.V9");
    pipeline.OnFrameSubmitted(frame, frame.SubmissionToken());
    device.WaitForIdle();
    if (options.SliceReadback.IsValid())
    {
        if (const auto* visible = static_cast<const uint32_t*>(device.MapBuffer(options.SliceReadback)))
        {
            result.PhaseBVisible = 0u;
            for (uint32_t instance = 0; instance < phaseBSlice.visibilityCount; ++instance)
                *result.PhaseBVisible += visible[instance] != 0u ? 1u : 0u;
            device.UnmapBuffer(options.SliceReadback);
        }
    }
    return result;
}
} // namespace

// After a camera cut, phase B draws the whole revealed scene in the frame of the cut. A still view then draws it in
// phase A: the first frame whose cull is elided keeps an empty phase-B slice, so its depth recover draws nothing.
TEST(RGGpuDriven, TheSliceOfPhaseBIsEmptyInTheFirstElidedFrameAfterACut)
{
    RG_REQUIRE_DEVICE(device);
    ASSERT_TRUE(PackagesLoad({"Shaders/frustum_culling.shaderpkg", "Shaders/hzb_culling.shaderpkg"}));
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUCullingPipeline::SetHzbCullingShaderLoader(&TestShaderLoader);

    auto scene = GPUSceneFactory::CreateSmallScene(device.get());
    constexpr uint32_t kInstanceCount = 8u;
    for (uint32_t index = 0; index < kInstanceCount; ++index)
        scene->AddInstance(GPUInstance{});
    scene->FlushGPUBuffers();

    auto pipeline = GPUCullingFactory::CreateBalanced(device.get());
    FramePools pools(device.get());
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    const TextureHandle hzb = MakeStandInHzbSized(*device, 64u, 64u, 7u, "Test.HZB.Cut");
    const BufferHandle readback = device->CreateReadbackBuffer(kInstanceCount * sizeof(uint32_t), "Test.PhaseBSlice");
    ASSERT_TRUE(readback.IsValid());

    constexpr uint64_t kMaxSettleFrames = 16u;
    uint64_t nextFrame = 0u;
    const OcclusionStepOptions away{.LooksAway = true, .SliceReadback = readback};
    const OcclusionStepOptions towards{.SliceReadback = readback};
    ElidedOcclusionStepResult settledAway{};
    for (uint64_t step = 0; step < kMaxSettleFrames && !settledAway.CullElided; ++step)
        settledAway = RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzb, 7u, nextFrame++, away);
    ASSERT_TRUE(settledAway.CullElided) << "the cull did not settle on the view that sees nothing";
    ASSERT_EQ(settledAway.PhaseBVisible, 0u);

    ElidedOcclusionStepResult step = RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzb, 7u, nextFrame++, towards);
    ASSERT_FALSE(step.CullElided) << "the cut must wake the cull";
    ASSERT_EQ(step.PhaseBVisible, kInstanceCount) << "phase B draws the revealed scene in the frame of the cut";
    for (uint64_t settle = 0; settle < kMaxSettleFrames && !step.CullElided; ++settle)
        step = RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzb, 7u, nextFrame++, towards);
    ASSERT_TRUE(step.CullElided) << "the cull did not settle after the cut";
    EXPECT_EQ(step.PhaseBVisible, 0u) << "the slice that an elided frame keeps must hold no instance to recover";

    device->DestroyBuffer(readback);
    device->DestroyTexture(hzb);
}

// A same-aspect pyramid resize keeps ViewCullingInput byte-identical. Phase B must still wake on
// that frame, refresh the occlusion history for phase A on the next frame and then settle back into elision.
TEST(RGGpuDriven, PhaseBPyramidResizeAtSamePoseBreaksCullElisionAndResettles)
{
    RG_REQUIRE_DEVICE(device);
    ASSERT_TRUE(PackagesLoad({"Shaders/frustum_culling.shaderpkg", "Shaders/hzb_culling.shaderpkg"}));
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUCullingPipeline::SetHzbCullingShaderLoader(&TestShaderLoader);

    auto scene = GPUSceneFactory::CreateSmallScene(device.get());
    constexpr uint32_t kInstanceCount = 8u;
    for (uint32_t index = 0; index < kInstanceCount; ++index)
        scene->AddInstance(GPUInstance{});
    scene->FlushGPUBuffers();

    auto pipeline = GPUCullingFactory::CreateBalanced(device.get());
    FramePools pools(device.get());
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

    const TextureHandle hzbSmall = MakeStandInHzbSized(*device, 64u, 64u, 7u, "Test.HZB.64");
    const TextureHandle hzbLarge = MakeStandInHzbSized(*device, 128u, 128u, 8u, "Test.HZB.128");

    constexpr uint64_t kMaxSettleFrames = 16u;
    uint64_t nextFrame = 0u;
    ElidedOcclusionStepResult settled{};
    for (uint64_t step = 0; step < kMaxSettleFrames && !settled.CullElided; ++step)
        settled = RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzbSmall, 7u, nextFrame++);
    ASSERT_TRUE(settled.CullElided) << "cull did not settle at 64x64";
    EXPECT_FALSE(settled.WillRunPhaseB);
    EXPECT_FALSE(settled.PhaseADeclared);
    EXPECT_FALSE(settled.PhaseBDeclared);

    const ElidedOcclusionStepResult afterResize =
        RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzbLarge, 8u, nextFrame++);
    EXPECT_FALSE(afterResize.CullElided) << "a resized HZB pyramid must disengage cull elision";
    EXPECT_TRUE(afterResize.WillRunPhaseB) << "pyramid build check must match phase-B wake";
    EXPECT_TRUE(afterResize.PhaseBDeclared) << "phase B must dispatch against the resized pyramid";
    EXPECT_GT(afterResize.VisibilityWriteEpoch, settled.VisibilityWriteEpoch);
    EXPECT_EQ(afterResize.SkippedCount, settled.SkippedCount)
        << "a frame woken by a resized pyramid must not count as skipped";

    const ElidedOcclusionStepResult followUp =
        RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzbLarge, 8u, nextFrame++);
    EXPECT_FALSE(followUp.CullElided) << "the frame after wake must run phase A against the updated prevVisible";
    EXPECT_TRUE(followUp.WillRunPhaseB);
    EXPECT_TRUE(followUp.PhaseADeclared);
    EXPECT_TRUE(followUp.PhaseBDeclared);

    ElidedOcclusionStepResult resettled{};
    for (uint64_t step = 0; step < kMaxSettleFrames && !resettled.CullElided; ++step)
        resettled = RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzbLarge, 8u, nextFrame++);
    ASSERT_TRUE(resettled.CullElided) << "cull must re-elide cleanly at steady 128x128";
    EXPECT_FALSE(resettled.WillRunPhaseB);
    EXPECT_FALSE(resettled.PhaseADeclared);
    EXPECT_FALSE(resettled.PhaseBDeclared);

    device->DestroyTexture(hzbLarge);
    device->DestroyTexture(hzbSmall);
}

// Phase B reads the visibility history before it rewrites it. In a frame that skips the cull and wakes phase B alone,
// no read of phase A comes first, so the barrier of phase B itself opens the last frame's write for a shader read.
TEST(RGGpuDriven, PhaseBAloneDeclaresItsReadOfTheVisibilityHistory)
{
    RG_REQUIRE_DEVICE(device);
    ASSERT_TRUE(PackagesLoad({"Shaders/frustum_culling.shaderpkg", "Shaders/hzb_culling.shaderpkg"}));
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUCullingPipeline::SetHzbCullingShaderLoader(&TestShaderLoader);

    auto scene = GPUSceneFactory::CreateSmallScene(device.get());
    scene->AddInstance(GPUInstance{});
    scene->FlushGPUBuffers();
    auto pipeline = GPUCullingFactory::CreateBalanced(device.get());
    FramePools pools(device.get());
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    const TextureHandle hzbSmall = MakeStandInHzbSized(*device, 64u, 64u, 7u, "Test.HZB.64");
    const TextureHandle hzbLarge = MakeStandInHzbSized(*device, 128u, 128u, 8u, "Test.HZB.128");

    constexpr uint64_t kMaxSettleFrames = 16u;
    uint64_t nextFrame = 0u;
    ElidedOcclusionStepResult settled{};
    while (nextFrame < kMaxSettleFrames && !settled.CullElided)
        settled = RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzbSmall, 7u, nextFrame++);
    ASSERT_TRUE(settled.CullElided) << "the cull did not settle; the check is void";

    // A pyramid of another size wakes phase B, and the frame's inputs are the same, so phase A stays skipped.
    const ElidedOcclusionStepResult alone =
        RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzbLarge, 8u, nextFrame++);
    ASSERT_FALSE(alone.PhaseADeclared) << "phase A ran, and its read covers phase B; the check is void";
    ASSERT_TRUE(alone.PhaseBDeclared) << "phase B did not run; the check is void";
    EXPECT_TRUE(alone.PhaseBHistoryAccess & RGAccessMask::ShaderWrite);
    EXPECT_TRUE(alone.PhaseBHistoryAccess & RGAccessMask::ShaderRead)
        << "phase B reads a history whose last write no barrier made visible to a shader read";

    device->DestroyTexture(hzbLarge);
    device->DestroyTexture(hzbSmall);
}

// WillRunOcclusionCullPass and ScheduleOcclusionCullPass share one decision on an elided frame,
// including when the view has an unrecorded pyramid history or no history yet because the HZB
// pipeline only became available after EndFrameRG.
TEST(RGGpuDriven, WillRunOcclusionCullPassAgreesWithScheduleWhenHistoryIsMissingOrUnrecorded)
{
    RG_REQUIRE_DEVICE(device);
    ASSERT_TRUE(PackagesLoad({"Shaders/frustum_culling.shaderpkg", "Shaders/hzb_culling.shaderpkg"}));
    GPUScene::SetCullingShaderLoader(&TestShaderLoader);
    GPUCullingPipeline::SetHzbCullingShaderLoader(&TestShaderLoader);

    struct ScopedHzbLoaderRestore
    {
        ~ScopedHzbLoaderRestore() { GPUCullingPipeline::SetHzbCullingShaderLoader(&TestShaderLoader); }
    } loaderRestore;

    auto scene = GPUSceneFactory::CreateSmallScene(device.get());
    scene->AddInstance(GPUInstance{});
    scene->FlushGPUBuffers();

    FramePools pools(device.get());
    RGFrame frame(device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    const TextureHandle hzbSmall = MakeStandInHzbSized(*device, 64u, 64u, 7u, "Test.HZB.Unrecorded");

    constexpr uint64_t kMaxSettleFrames = 16u;
    uint64_t nextFrame = 0u;

    // Case 1: phase A populated PrevVisibleView, but phase B never recorded a pyramid before
    // EndFrameRG settled into elision. On the first elided frame where phase B runs, both the
    // build query and the schedule must wake together.
    {
        auto pipeline = GPUCullingFactory::CreateBalanced(device.get());
        ElidedOcclusionStepResult settledWithoutPhaseB{};
        for (uint64_t step = 0; step < kMaxSettleFrames && !settledWithoutPhaseB.CullElided; ++step)
        {
            settledWithoutPhaseB = RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzbSmall, 7u, nextFrame++,
                                                          {.SchedulePhaseB = false});
        }
        ASSERT_TRUE(settledWithoutPhaseB.CullElided) << "cull did not settle without phase B";

        const ElidedOcclusionStepResult firstPhaseB =
            RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzbSmall, 7u, nextFrame++);
        EXPECT_EQ(firstPhaseB.WillRunPhaseB, firstPhaseB.PhaseBDeclared)
            << "WillRunOcclusionCullPass must agree with ScheduleOcclusionCullPass when pyramid history is unrecorded";
        EXPECT_TRUE(firstPhaseB.WillRunPhaseB);
        EXPECT_TRUE(firstPhaseB.PhaseBDeclared);
        EXPECT_FALSE(firstPhaseB.CullElided);

        ElidedOcclusionStepResult resettled{};
        for (uint64_t step = 0; step < kMaxSettleFrames && !resettled.CullElided; ++step)
            resettled = RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzbSmall, 7u, nextFrame++);
        ASSERT_TRUE(resettled.CullElided) << "cull did not re-settle once pyramid history was recorded";
        EXPECT_FALSE(resettled.WillRunPhaseB);
        EXPECT_FALSE(resettled.PhaseBDeclared);
    }

    // Case 2: the HZB shader was unavailable during settle, so EndFrameRG fell back to plain
    // frustum culling and never created a PrevVisibleView entry. When the shader becomes available
    // after EndFrameRG on an elided frame, both the build query and the schedule must agree.
    {
        auto pipeline = GPUCullingFactory::CreateBalanced(device.get());
        auto missingShaderLoader = [](const char*) -> std::vector<uint8_t> { return {}; };
        GPUCullingPipeline::SetHzbCullingShaderLoader(missingShaderLoader);

        ElidedOcclusionStepResult settledWithoutHistory{};
        for (uint64_t step = 0; step < kMaxSettleFrames && !settledWithoutHistory.CullElided; ++step)
        {
            settledWithoutHistory = RunElidedOcclusionStep(*device, frame, *pipeline, *scene, hzbSmall, 7u, nextFrame++,
                                                           {.SchedulePhaseB = false});
        }
        ASSERT_TRUE(settledWithoutHistory.CullElided) << "cull did not settle on frustum fallback";

        frame.BeginFrame(nextFrame++);
        const RGTexture hzb = frame.ImportExternalTexture("Test.HZB", hzbSmall, ResourceState::Common,
                                                          TextureFormat::R32_FLOAT, 7u, 1u);
        ElisionFrameContext elisionContext{};
        elisionContext.AllowElision = true;
        pipeline->SetElisionFrameContext(elisionContext);

        pipeline->BeginFrame(&frame, scene.get());
        ViewCullingInput view = MakeView(/*viewId=*/9, scene->GetInstanceCount());
        view.reserveOcclusionSlice = true;
        pipeline->SubmitView(view);
        pipeline->EndFrame();
        ASSERT_TRUE(pipeline->WasElidedThisFrame()) << "EndFrameRG must still be elided before the shader arrives";

        GPUCullingPipeline::SetHzbCullingShaderLoader(&TestShaderLoader);
        const bool willRun = pipeline->WillRunOcclusionCullPass(frame, 9, hzb, 7u);
        pipeline->ScheduleOcclusionCullPass(frame, scene.get(), 9, hzb, 7u);

        BufferDesc bufferDesc{};
        bufferDesc.size = 256;
        bufferDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        const RGBuffer out = frame.CreateBuffer("Out", bufferDesc);
        frame.AddComputePass("Reader", 0,
                             [&pipeline, out](RGPassBuilder& builder)
                             {
                                 builder.Read(pipeline->GetVisibilityRG());
                                 builder.Write(out);
                             },
                             [](RGContext&) {});
        frame.MarkOutput(out);

        const bool phaseBDeclared = RGQuery::CountDeclared(frame.Graph(), RGQuery::Exact{"GPUCulling.View9.C253"}) == 1u;
        EXPECT_EQ(willRun, phaseBDeclared)
            << "WillRunOcclusionCullPass must agree with ScheduleOcclusionCullPass when history is missing";
        EXPECT_TRUE(willRun);
        EXPECT_TRUE(phaseBDeclared);
        EXPECT_FALSE(pipeline->WasElidedThisFrame());

        frame.Execute();
        pipeline->OnFrameSubmitted(frame, frame.SubmissionToken());
        device->WaitForIdle();
    }

    device->DestroyTexture(hzbSmall);
}
#endif
