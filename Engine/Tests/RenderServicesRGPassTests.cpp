#include <gtest/gtest.h>

#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowFrameInfo.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/DrawCommandProducer.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSsboLayout.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/PointShadowAtlasPlanner.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/DrawProducerRegistry.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/HzbCullingStrategy.h"
#include "Rendering/Core/NoneCullingStrategy.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "AssetCore/GUID.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "FramePools.h"
#include "RGRecordStubDevice.h"
#include "TestCameraEye.h"
#include "Types/StringId.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

#include "PerFrameWritePoolRotation.h"
#include "RenderServicesTestAccess.h"
#include "ShadowMapRenderFeatureTestAccess.h"
#include "ViewRegistryTestAccess.h"
#include "TestDeviceHelper.h"

// Slice-3 pins for the RenderGraph pass arms (AddWorldPassForView /
// AddWorldDepthPrepassForView / AddShadowCascadePassForView /
// AddAreaShadowPassForView on RGFrame). Twin of
// RenderServicesContributorDispatchTests for the new arms, plus the
// attachment/ordering/shadow-identity contracts the old graph faked with
// order fences, activation predicates and PreventCulling.

namespace
{

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(Rendering::IDevice* d) : Persistent(d), Transient(d), Ring(d, 2, 65536) {}
};

TextureDesc ColorTargetDesc(uint32_t samples = 1,
                            TextureFormat format = TextureFormat::RGBA8_UNORM)
{
    TextureDesc d{};
    d.width = 64;
    d.height = 64;
    d.depth = 1;
    d.mipLevels = 1;
    d.arrayLayers = 1;
    d.sampleCount = samples;
    d.format = static_cast<uint32_t>(format);
    d.usage = static_cast<uint32_t>(TextureUsage::RenderTarget);
    return d;
}

TextureDesc DepthTargetDesc()
{
    TextureDesc d = ColorTargetDesc();
    d.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    d.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
    return d;
}

// Common per-test stand-up: device + RenderServices + one view with a clear
// request (clear-only frames must still declare/run the world pass).
struct RsFixture
{
    std::unique_ptr<Rendering::IDevice> Device;
    RenderServices Rs;
    ViewId View{};

    bool Up()
    {
        Device = CreateVulkanDeviceFast();
        if (!Device)
            return false;
        if (!Rs.Initialize(Device.get()))
            return false;
        const CameraId camId = Rs.Views().AllocateCamera("RGPassTestCam");
        CameraData cd{};
        cd.view = Mathematics::Matrix4x4::Identity();
        cd.proj = Mathematics::Matrix4x4::Identity();
        cd.viewProj = Mathematics::Matrix4x4::Identity();
        Rs.Views().SetCameraData(camId, ::GameEngine::Tests::TestCameraWithEye(cd), {0.1f, 1000.0f});
        View = Rs.Views().AllocateView("RGPassTestView", camId);
        Rs.Views().SetViewRenderLayerMask(View, GameEngine::Rendering::RenderLayerMask::Default());
        Rendering::ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearColorValue.a = 1.0f;
        clear.clearDepth = true;
        clear.clearDepthValue = 0.0f;
        // Targets stay 0 — the RenderGraph arms take frame-local values; the view
        // carries only the clear config (and camera) for the new path.
        Rs.Views().SetViewTargets(View, 0, 0, 0, clear);
        return true;
    }

    void Down()
    {
        Rs.Shutdown();
        Device->Shutdown();
    }
};

size_t ScheduledIndexOf(const RenderGraph::RGGraph& g, RenderGraph::RGPassId pass)
{
    const auto& order = g.ScheduledOrder();
    for (size_t i = 0; i < order.size(); ++i)
        if (order[i] == pass)
            return i;
    return SIZE_MAX;
}

// Declared-access lookups by name, for contracts whose resources and passes are
// private to the declaring translation unit. Both scan the flat access records,
// so kInvalidId means "no pass declared any access on it" — which for a bound
// resource is itself the defect.
RenderGraph::RGPassId PassIdByName(const RenderGraph::RGGraph& g, const std::string& name)
{
    for (const RenderGraph::RGAccessRecord& a : g.Accesses())
        if (name == g.PassName(a.Pass))
            return a.Pass;
    return RenderGraph::kInvalidId;
}

bool HasScopeRow(const RenderGraph::RGFrame::RGProfilingSnapshot& profiling, const std::string& name)
{
    for (const RenderGraph::RGFrame::RGScopeTiming& scope : profiling.Scopes)
        if (name == scope.Name)
            return true;
    return false;
}

RenderGraph::RGResourceId ResourceIdByName(const RenderGraph::RGGraph& g, const std::string& name)
{
    for (const RenderGraph::RGAccessRecord& a : g.Accesses())
        if (name == g.ResourceName(a.Resource))
            return a.Resource;
    return RenderGraph::kInvalidId;
}

// Minimal StandardPBR registration via the RenderServices surface — enough for
// the material to earn a MaterialParams SSBO index (headless: the pipeline
// compile no-ops without an Engine, but index assignment does not depend on it).
Material* RegisterPackGateMaterial(RenderServices& rs, const GUID& guid, const char* name)
{
    MaterialDocument doc{};
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    return rs.Materials().RegisterMaterialFromDocument(guid, doc);
}

// Reads the single D32 texel of `layer` out of a persistent 1x1 depth fallback.
//
// The fallbacks are the engine's live resources, so the caller's texture is left
// in DepthSampled — the state its consumers bind it in — not in CopySource.
// Returns a sentinel that is not a legal depth value, so a copy that silently
// wrote nothing cannot be mistaken for a reverse-Z far texel of 0.0.
float ReadDepthFallbackTexel(RsFixture& f, TextureHandle tex, uint32_t layer)
{
    constexpr float kNotRead = -1.0f;

    const BufferHandle readback =
        f.Device->CreateReadbackBuffer(sizeof(float), "DepthFallbackTexelReadback");
    if (!readback.IsValid())
        return kNotRead;

    auto cl = f.Device->CreateCommandList(Rendering::IDevice::QueueType::Graphics);
    if (!cl)
    {
        f.Device->DestroyBuffer(readback);
        return kNotRead;
    }
    cl->Begin();
    cl->Barrier(Rendering::ResourceBarrier::CreateTextureBarrier(
        tex, Rendering::ResourceState::DepthSampled, Rendering::ResourceState::CopySource,
        /*baseMip*/ 0, /*levelCount*/ 1, /*baseLayer*/ layer, /*layerCount*/ 1));
    cl->CopyTextureSubresourceToBuffer(tex, /*mip*/ 0, layer, readback,
                                       /*width*/ 1, /*height*/ 1, /*srcX*/ 0, /*srcY*/ 0,
                                       /*dstOffset*/ 0, /*dstRowPitch*/ sizeof(float));
    cl->Barrier(Rendering::ResourceBarrier::CreateTextureBarrier(
        tex, Rendering::ResourceState::CopySource, Rendering::ResourceState::DepthSampled,
        /*baseMip*/ 0, /*levelCount*/ 1, /*baseLayer*/ layer, /*layerCount*/ 1));
    cl->End();
    Rendering::CommandList* raw = cl.get();
    f.Device->ExecuteCommandLists({raw});
    f.Device->FinalizeFrame();
    f.Device->WaitForIdle();

    float texel = kNotRead;
    if (const void* mapped = f.Device->MapBuffer(readback))
    {
        std::memcpy(&texel, mapped, sizeof(texel));
        f.Device->UnmapBuffer(readback);
    }
    f.Device->DestroyBuffer(readback);
    return texel;
}

} // namespace

// T1 + T2 — the contributor-dispatch twin on the RenderGraph arms, plus the
// fence-free prepass->world ordering contract: WAW + the Load-derived read
// schedule the prepass first and give the world's depth test visibility of
// the prepass's writes. Both passes run on a clear-only frame (no draws).
TEST(RenderServicesRGPassTests, ContributorDispatchAndPrepassOrderingWithoutFence)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        int forwardCalls = 0;
        int depthCalls = 0;
        auto fwdHandle = f.Rs.RegisterForwardEmit(
            [&](ForwardEmitContext& ctx)
            {
                if (ctx.ViewId == f.View)
                    ++forwardCalls;
            });
        auto depHandle = f.Rs.RegisterDepthEmit(
            [&](DepthEmitContext& ctx, DepthPassType)
            {
                if (ctx.ViewId == f.View)
                    ++depthCalls;
            });

        RenderGraph::RGTexture color = frame.ImportPersistentTexture("RGT1.Color", ColorTargetDesc());
        RenderGraph::RGTexture depth = frame.ImportPersistentTexture("RGT1.Depth", DepthTargetDesc());

        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        ASSERT_TRUE(f.Rs.GetEntityBatchKeys(f.View).empty());

        // Fixed order, steps 1-3 (all graceful no-ops on an empty scene).
        f.Rs.ScheduleGpuSkinningAndRetarget(frame);
        f.Rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        f.Rs.ScheduleWorldBucketerDispatches(frame);

        const RenderGraph::RGPass prepass = f.Rs.AddWorldDepthPrepassForView(frame, f.View, depth, 0.0f);
        ASSERT_TRUE(prepass.IsValid());

        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        const auto world = f.Rs.AddWorldPassForView(frame, f.View, targets);
        ASSERT_TRUE(world.Pass.IsValid());
        EXPECT_EQ(world.EffectiveColor.Id, color.Id) << "no resolve: effective = color";

        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();

        EXPECT_GE(forwardCalls, 1) << "forward emit must run with empty entity keys";
        EXPECT_GE(depthCalls, 1) << "depth emit must run with empty entity keys";
        EXPECT_EQ(frame.Stats().RenderPassesBegun, 2u)
            << "clear-only frame: prepass + world both begin their render passes";
        // F5 negative: a keyword-less world (no Shadows) must NOT have
        // allocated a shadow array — the pool holds exactly the two targets.
        EXPECT_EQ(pools.Persistent.Size(), 2u)
            << "keyword-less views must not allocate shadow arrays";

        EXPECT_FALSE(frame.Graph().IsCulled(prepass.Id))
            << "world's AttachDepth(Load) derives the read that keeps the prepass";
        const size_t prepassIdx = ScheduledIndexOf(frame.Graph(), prepass.Id);
        const size_t worldIdx = ScheduledIndexOf(frame.Graph(), world.Pass.Id);
        ASSERT_NE(prepassIdx, SIZE_MAX);
        ASSERT_NE(worldIdx, SIZE_MAX);
        EXPECT_LT(prepassIdx, worldIdx) << "prepass before world — no order fence required";

        // The depth test READS prepass results: visibility, not just
        // availability, of the prepass's depth writes.
        bool sawDepthChain = false;
        for (const RenderGraph::RGBarrier& b : frame.Graph().Barriers())
            if (b.Resource == depth.Id && (b.SrcAccess & RenderGraph::RGAccessMask::DepthWrite) != 0 &&
                (b.DstAccess & RenderGraph::RGAccessMask::DepthRead) != 0)
                sawDepthChain = true;
        EXPECT_TRUE(sawDepthChain) << "world depth test must chain from the prepass write";

        fwdHandle.Reset();
        depHandle.Reset();
    }
    f.Down();
}

// The world pass opens each contributor draw's scope row under the name its producer registered.
// A draw recorded under another producer's scope, or under none, loses its producer's row.
TEST(RenderServicesRGPassTests, WorldPassScopeRowsNameEachContributorsRegisteredProducer)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    bool statisticsSupported = false;
    {
        const Rendering::DrawProducerId terrain = Rendering::DrawProducerRegistry::Register("Terrain");
        const Rendering::DrawProducerId grass = Rendering::DrawProducerRegistry::Register("Grass");
        ASSERT_NE(terrain, grass);

        auto fwdHandle = f.Rs.RegisterForwardEmit(
            [&](ForwardEmitContext& ctx)
            {
                if (ctx.ViewId != f.View)
                    return;
                for (const Rendering::DrawProducerId producer : {terrain, grass})
                {
                    DrawCommand cmd{};
                    cmd.Producer = producer;
                    ctx.Services->EmitForwardCommand(ctx.ViewId, cmd, ForwardDrawDepth::ColourPass);
                }
            });

        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.SetProfilingEnabled(true);
        frame.SetPipelineStatisticsEnabled(true);
        statisticsSupported = frame.PipelineStatisticsSupported();

        std::string worldName;
        for (uint64_t frameIndex = 0; statisticsSupported && frameIndex < 3; ++frameIndex)
        {
            frame.BeginFrame(frameIndex);
            RenderGraph::RGTexture color = frame.ImportPersistentTexture("RGScope.Color", ColorTargetDesc());
            RenderGraph::RGTexture depth = frame.ImportPersistentTexture("RGScope.Depth", DepthTargetDesc());
            f.Rs.BeginWorldDrawFrame();
            f.Rs.BuildWorldBatchKeys();
            RenderServices::WorldPassTargetsRG targets{};
            targets.Color = color;
            targets.Depth = depth;
            const auto world = f.Rs.AddWorldPassForView(frame, f.View, targets);
            ASSERT_TRUE(world.Pass.IsValid());
            worldName = frame.Graph().PassName(world.Pass.Id);
            frame.MarkOutput(world.EffectiveColor);
            frame.Execute();
            f.Device->WaitForIdle();
        }

        const RenderGraph::RGFrame::RGProfilingSnapshot profiling = frame.LastFrameProfiling();
        if (statisticsSupported)
        {
            EXPECT_TRUE(HasScopeRow(profiling, worldName + ".Terrain")) << "the Terrain draw opens the Terrain row";
            EXPECT_TRUE(HasScopeRow(profiling, worldName + ".Grass")) << "the Grass draw opens the Grass row";
            EXPECT_FALSE(HasScopeRow(profiling, worldName + ".Other"))
                << "every draw of the pass is under its producer's row";
        }

        fwdHandle.Reset();
    }
    f.Down();
    if (!statisticsSupported)
        GTEST_SKIP() << "no pipeline-statistics queries on this device";
}

// The camera prepass opens each contributor head's scope row under the name its producer registered.
// The Terrain head is a camera prepass head. The Grass head is a non-occluding head that the camera
// prepass draws because the view declares no non-occluding prepass.
TEST(RenderServicesRGPassTests, DepthPrepassScopeRowsNameEachContributorsRegisteredProducer)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    bool statisticsSupported = false;
    {
        const Rendering::DrawProducerId terrain = Rendering::DrawProducerRegistry::Register("Terrain");
        const Rendering::DrawProducerId grass = Rendering::DrawProducerRegistry::Register("Grass");
        ASSERT_NE(terrain, grass);

        auto fwdHandle = f.Rs.RegisterForwardEmit(
            [&](ForwardEmitContext& ctx)
            {
                if (ctx.ViewId != f.View)
                    return;
                DrawCommand terrainDraw{};
                terrainDraw.Producer = terrain;
                ctx.Services->EmitForwardCommand(ctx.ViewId, terrainDraw, ForwardDrawDepth::Prepass, &terrainDraw);
                DrawCommand grassDraw{};
                grassDraw.Producer = grass;
                ctx.Services->EmitForwardCommand(ctx.ViewId, grassDraw, ForwardDrawDepth::PrepassNonOccluding,
                                                 &grassDraw);
            });

        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.SetProfilingEnabled(true);
        frame.SetPipelineStatisticsEnabled(true);
        statisticsSupported = frame.PipelineStatisticsSupported();

        std::string prepassName;
        for (uint64_t frameIndex = 0; statisticsSupported && frameIndex < 3; ++frameIndex)
        {
            frame.BeginFrame(frameIndex);
            RenderGraph::RGTexture color = frame.ImportPersistentTexture("RGDepthScope.Color", ColorTargetDesc());
            RenderGraph::RGTexture depth = frame.ImportPersistentTexture("RGDepthScope.Depth", DepthTargetDesc());
            f.Rs.BeginWorldDrawFrame();
            f.Rs.BuildWorldBatchKeys();
            const RenderGraph::RGPass prepass = f.Rs.AddWorldDepthPrepassForView(frame, f.View, depth, 0.0f);
            ASSERT_TRUE(prepass.IsValid());
            prepassName = frame.Graph().PassName(prepass.Id);
            RenderServices::WorldPassTargetsRG targets{};
            targets.Color = color;
            targets.Depth = depth;
            const auto world = f.Rs.AddWorldPassForView(frame, f.View, targets);
            ASSERT_TRUE(world.Pass.IsValid());
            frame.MarkOutput(world.EffectiveColor);
            frame.Execute();
            f.Device->WaitForIdle();
        }

        const RenderGraph::RGFrame::RGProfilingSnapshot profiling = frame.LastFrameProfiling();
        if (statisticsSupported)
        {
            EXPECT_TRUE(HasScopeRow(profiling, prepassName + ".Terrain")) << "the Terrain head opens the Terrain row";
            EXPECT_TRUE(HasScopeRow(profiling, prepassName + ".Grass")) << "the Grass head opens the Grass row";
            EXPECT_FALSE(HasScopeRow(profiling, prepassName + ".Other"))
                << "every head of the prepass is under its producer's row";
        }

        fwdHandle.Reset();
    }
    f.Down();
    if (!statisticsSupported)
        GTEST_SKIP() << "no pipeline-statistics queries on this device";
}

// T2b — the EmitForwardSampledRead declare-hook: a producer-emitted forward
// draw that samples a graph-written texture descriptor-direct (probe-face
// ocean cascades) registers the import at emit time, and the view's world
// pass declares it as SampledVertex — ordering the writing pass first and
// restoring ShaderReadOnly with a scope that covers the vertex stage.
TEST(RenderServicesRGPassTests, ForwardSampledReadDeclaresOnWorldPass)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient,
                                   &pools.Ring);
        frame.BeginFrame(0);

        RenderGraph::RGTexture color =
            frame.ImportPersistentTexture("RGT2b.Color", ColorTargetDesc());
        RenderGraph::RGTexture depth =
            frame.ImportPersistentTexture("RGT2b.Depth", DepthTargetDesc());

        // Stand-in sim cascade: storage-written by an early pass, sampled
        // descriptor-direct by an emitted forward draw.
        TextureDesc cascadeDesc = ColorTargetDesc();
        cascadeDesc.usage =
            static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource);
        RenderGraph::RGTexture cascade =
            frame.ImportPersistentTexture("RGT2b.Cascade", cascadeDesc);

        const RenderGraph::RGPass sim = frame.AddPass(
            "RGT2b.Sim", Rendering::PassPhase::kEarlySetup,
            [&](RenderGraph::RGPassBuilder& p)
            { p.Write(cascade, RenderGraph::RGTextureWrite::Storage); },
            [](RenderGraph::RGContext&) {});
        ASSERT_TRUE(sim.IsValid());

        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        f.Rs.ScheduleGpuSkinningAndRetarget(frame);
        f.Rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        f.Rs.ScheduleWorldBucketerDispatches(frame);

        f.Rs.EmitForwardSampledRead(frame, f.View, cascade);

        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        const auto world = f.Rs.AddWorldPassForView(frame, f.View, targets);
        ASSERT_TRUE(world.Pass.IsValid());

        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();

        EXPECT_FALSE(frame.Graph().IsCulled(sim.Id))
            << "declared read must keep the writing sim alive";
        const size_t simIdx = ScheduledIndexOf(frame.Graph(), sim.Id);
        const size_t worldIdx = ScheduledIndexOf(frame.Graph(), world.Pass.Id);
        ASSERT_NE(simIdx, SIZE_MAX);
        ASSERT_NE(worldIdx, SIZE_MAX);
        EXPECT_LT(simIdx, worldIdx) << "sim write must schedule before the sampling draw";

        // The restore is the SampledVertex scope: storage write -> shader read
        // visible to the VERTEX stage (vertex modifiers sample these), image
        // back in ShaderReadOnly.
        bool sawSampledVertexRestore = false;
        for (const RenderGraph::RGBarrier& b : frame.Graph().Barriers())
        {
            if (b.Resource != cascade.Id)
                continue;
            if ((b.SrcAccess & RenderGraph::RGAccessMask::ShaderWrite) == 0 ||
                (b.DstAccess & RenderGraph::RGAccessMask::ShaderRead) == 0)
                continue;
            if (b.NewLayout != RenderGraph::RGImageLayout::ShaderReadOnly)
                continue;
            EXPECT_NE(b.DstStage & RenderGraph::RGStage::VertexShader, 0u)
                << "SampledVertex read must cover the vertex stage";
            EXPECT_NE(b.DstStage & RenderGraph::RGStage::FragmentShader, 0u)
                << "SampledVertex read must cover the fragment stage";
            sawSampledVertexRestore = true;
        }
        EXPECT_TRUE(sawSampledVertexRestore)
            << "world pass must declare the emitted sampled read (write->read barrier)";
    }
    f.Down();
}

// T3 — attachment semantics: the clear-vs-load gate and read-only depth.
TEST(RenderServicesRGPassTests, WorldAttachmentClearLoadAndReadOnlyDepth)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

        // Frame 0: clearColor requested, color not initialized -> Clear; no
        // prepass -> depth ReadWrite + cleared.
        frame.BeginFrame(0);
        RenderGraph::RGTexture color = frame.ImportPersistentTexture("RGT3.Color", ColorTargetDesc());
        RenderGraph::RGTexture depth = frame.ImportPersistentTexture("RGT3.Depth", DepthTargetDesc());
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();

        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        auto world = f.Rs.AddWorldPassForView(frame, f.View, targets);
        ASSERT_TRUE(world.Pass.IsValid());
        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();

        const RenderGraph::RGAttachmentRec* colorRec = nullptr;
        const RenderGraph::RGAttachmentRec* depthRec = nullptr;
        for (const auto& rec : frame.Attachments())
        {
            if (rec.Tex == color.Id) colorRec = &rec;
            if (rec.Tex == depth.Id) depthRec = &rec;
        }
        ASSERT_NE(colorRec, nullptr);
        ASSERT_NE(depthRec, nullptr);
        EXPECT_EQ(colorRec->Ops.Load, RenderGraph::RGLoadOp::Clear)
            << "clear requested + color uninitialized => Clear";
        EXPECT_EQ(depthRec->Ops.Load, RenderGraph::RGLoadOp::Clear) << "no prepass => world clears depth";
        EXPECT_FALSE(depthRec->ReadOnly) << "no prepass => world writes depth";

        // Frame 1: the sky backdrop initialized the color ->
        // Load; a declared prepass flips depth to read-only.
        frame.BeginFrame(1);
        color = frame.ImportPersistentTexture("RGT3.Color", ColorTargetDesc());
        depth = frame.ImportPersistentTexture("RGT3.Depth", DepthTargetDesc());
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        f.Rs.Views().MarkViewSkyBackdropScheduled(f.View);

        const RenderGraph::RGPass prepass = f.Rs.AddWorldDepthPrepassForView(frame, f.View, depth, 0.0f);
        ASSERT_TRUE(prepass.IsValid());
        targets.Color = color;
        targets.Depth = depth;
        world = f.Rs.AddWorldPassForView(frame, f.View, targets);
        ASSERT_TRUE(world.Pass.IsValid());
        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();

        colorRec = nullptr;
        depthRec = nullptr;
        for (const auto& rec : frame.Attachments())
        {
            if (rec.Tex == color.Id && rec.Pass == world.Pass.Id) colorRec = &rec;
            if (rec.Tex == depth.Id && rec.Pass == world.Pass.Id) depthRec = &rec;
        }
        ASSERT_NE(colorRec, nullptr);
        ASSERT_NE(depthRec, nullptr);
        EXPECT_EQ(colorRec->Ops.Load, RenderGraph::RGLoadOp::Load)
            << "color initialized => Load (blend-over semantics)";
        EXPECT_EQ(depthRec->Ops.Load, RenderGraph::RGLoadOp::Load) << "prepass declared => no world clear";
        EXPECT_TRUE(depthRec->ReadOnly) << "prepass declared, no forward-depth carve-out";
    }
    f.Down();
}

// T4 — the MSAA resolve three-way and the EffectiveColor contract.
TEST(RenderServicesRGPassTests, EffectiveColorFollowsResolveCollapseAndMismatch)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

        // (a) MSAA color + same-format 1-sample resolve => the world pass draws
        // the MSAA color and a resolve pass after it samples it into the resolve.
        frame.BeginFrame(0);
        TextureDesc sampledMsaa = ColorTargetDesc(4);
        sampledMsaa.usage |= static_cast<uint32_t>(TextureUsage::ShaderResource);
        RenderGraph::RGTexture msaa = frame.ImportPersistentTexture("RGT4.Msaa", sampledMsaa);
        RenderGraph::RGTexture resolve = frame.ImportPersistentTexture("RGT4.Resolve", ColorTargetDesc());
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = msaa;
        targets.Resolve = resolve;
        auto world = f.Rs.AddWorldPassForView(frame, f.View, targets);
        ASSERT_TRUE(world.Pass.IsValid());
        EXPECT_EQ(world.EffectiveColor.Id, resolve.Id);
        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();
        {
            const RenderGraph::RGAttachmentRec* rec = nullptr;
            for (const auto& r : frame.Attachments())
                if (r.Tex == msaa.Id)
                    rec = &r;
            ASSERT_NE(rec, nullptr);
            EXPECT_EQ(rec->Pass, world.Pass.Id);
            EXPECT_EQ(rec->Resolve, RenderGraph::kInvalidId) << "no attachment resolve on the world pass";
            const RenderGraph::RGPassId resolvePass =
                PassIdByName(frame.Graph(), std::string(frame.Graph().PassName(world.Pass.Id)) + ".ColorResolve");
            ASSERT_NE(resolvePass, RenderGraph::kInvalidId) << "the resolve pass is declared";
            EXPECT_TRUE(frame.Graph().HasReadAccess(resolvePass, msaa.Id));
            EXPECT_TRUE(frame.Graph().HasWriteAccess(resolvePass, resolve.Id));
            EXPECT_GT(ScheduledIndexOf(frame.Graph(), resolvePass), ScheduledIndexOf(frame.Graph(), world.Pass.Id));
        }

        // (b) MSAA off + pipeline resolve => collapse: render straight into
        // the resolve target.
        frame.BeginFrame(1);
        RenderGraph::RGTexture color1 = frame.ImportPersistentTexture("RGT4.Color1", ColorTargetDesc());
        RenderGraph::RGTexture pipeRes = frame.ImportPersistentTexture("RGT4.PipeRes", ColorTargetDesc());
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        targets = {};
        targets.Color = color1;
        targets.Resolve = pipeRes;
        targets.ResolveFromPipeline = true;
        world = f.Rs.AddWorldPassForView(frame, f.View, targets);
        ASSERT_TRUE(world.Pass.IsValid());
        EXPECT_EQ(world.EffectiveColor.Id, pipeRes.Id) << "collapse renders into the resolve";
        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();
        {
            bool attachedToPipeRes = false;
            bool attachedToColor1 = false;
            for (const auto& r : frame.Attachments())
            {
                if (r.Tex == pipeRes.Id) attachedToPipeRes = true;
                if (r.Tex == color1.Id) attachedToColor1 = true;
            }
            EXPECT_TRUE(attachedToPipeRes);
            EXPECT_FALSE(attachedToColor1) << "collapsed: the 1-sample color is not attached";
            EXPECT_EQ(PassIdByName(frame.Graph(), std::string(frame.Graph().PassName(world.Pass.Id)) + ".ColorResolve"),
                      RenderGraph::kInvalidId)
                << "a 1-sample color declares no resolve pass";
        }

        // (c) MSAA on + format-mismatched resolve => no resolve, effective =
        // the MSAA color itself.
        frame.BeginFrame(2);
        RenderGraph::RGTexture msaa2 = frame.ImportPersistentTexture("RGT4.Msaa2", ColorTargetDesc(4));
        RenderGraph::RGTexture badRes = frame.ImportPersistentTexture(
            "RGT4.BadRes", ColorTargetDesc(1, TextureFormat::R16G16B16A16_FLOAT));
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        targets = {};
        targets.Color = msaa2;
        targets.Resolve = badRes;
        world = f.Rs.AddWorldPassForView(frame, f.View, targets);
        ASSERT_TRUE(world.Pass.IsValid());
        EXPECT_EQ(world.EffectiveColor.Id, msaa2.Id) << "format mismatch: resolve skipped";
        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();
        EXPECT_EQ(PassIdByName(frame.Graph(), std::string(frame.Graph().PassName(world.Pass.Id)) + ".ColorResolve"),
                  RenderGraph::kInvalidId)
            << "a resolve target of another format declares no resolve pass";
    }
    f.Down();
}

// T5 — shadow cascade arms: declaration-time gating, ONE pool import shared
// by producer and consumer (the C2 pin through the real arms), per-layer
// attach ranges, and the feature's adoption of the pooled physical.
TEST(RenderServicesRGPassTests, ShadowCascadesShareOnePoolImportWithTheWorldPass)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 256;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        // Genuine no-caster gate: AFTER the emit step ran (with no producer
        // registered) — asserting before BuildWorldBatchKeys would pass for
        // the wrong reason (emits simply hadn't fired yet).
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        // No caster yet: ctx.ViewNeedsCascades is false, so the feature arm declines.
        {
            const FeatureDeclareContext noCaster = f.Rs.MakeFeatureDeclareContext(
                frame, f.View, cfg.NumCascades, cfg.Resolution, nullptr, {});
            EXPECT_FALSE(feature.DeclareCascadePass(frame, f.Rs, noCaster, 0, "Cascade0").IsValid());
        }

        // Synthetic caster: a depth contributor that emits into the shadow
        // cascade stream (HasShadowCasters via HasDepthCommands).
        auto depHandle = f.Rs.RegisterDepthEmit(
            [&](DepthEmitContext& ctx, DepthPassType passType)
            {
                if (ctx.ViewId == f.View && passType == DepthPassType::ShadowCascade)
                    ctx.Services->EmitDepthCommand(ctx.ViewId, passType, DrawCommand{});
            });
        f.Rs.BuildWorldBatchKeys(); // re-run the emit step with the producer live

        // The slice-4 CSM node contract: frame data cached BEFORE declaring.
        CascadeFrameData fd{};
        fd.NumCascades = 2;
        feature.CacheFrameData(f.View, fd);

        // Declare through the feature per-family entry (A1.1 S1). ctx snapshots
        // the now-live caster => ViewNeedsCascades true.
        const FeatureDeclareContext ctx = f.Rs.MakeFeatureDeclareContext(
            frame, f.View, cfg.NumCascades, cfg.Resolution, nullptr, {});
        const RenderGraph::RGPass c0 = feature.DeclareCascadePass(frame, f.Rs, ctx, 0, "Cascade0");
        const RenderGraph::RGPass c1 = feature.DeclareCascadePass(frame, f.Rs, ctx, 1, "Cascade1");
        ASSERT_TRUE(c0.IsValid());
        ASSERT_TRUE(c1.IsValid());
        // Out-of-range cascade rejected by the cached frame data.
        EXPECT_FALSE(feature.DeclareCascadePass(frame, f.Rs, ctx, 2, "Cascade2").IsValid());

        RenderGraph::RGTexture color = frame.ImportPersistentTexture("RGT5.Color", ColorTargetDesc());
        RenderGraph::RGTexture depth = frame.ImportPersistentTexture("RGT5.Depth", DepthTargetDesc());
        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        // The shadow-array import (and read) is gated on the Shadows keyword
        // — keyword-less views must not allocate an array they never sample.
        const auto world =
            f.Rs.AddWorldPassForView(frame, f.View, targets, MaterialKeyword::Shadows);
        ASSERT_TRUE(world.Pass.IsValid());

        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();

        // Per-layer attach recs on ONE shared resource id.
        const RenderGraph::RGAttachmentRec* rec0 = nullptr;
        const RenderGraph::RGAttachmentRec* rec1 = nullptr;
        for (const auto& r : frame.Attachments())
        {
            if (r.Pass == c0.Id) rec0 = &r;
            if (r.Pass == c1.Id) rec1 = &r;
        }
        ASSERT_NE(rec0, nullptr);
        ASSERT_NE(rec1, nullptr);
        EXPECT_EQ(rec0->Tex, rec1->Tex) << "both cascades attach the SAME pool import";
        EXPECT_EQ(rec0->Range.BaseLayer, 0u);
        EXPECT_EQ(rec1->Range.BaseLayer, 1u);
        EXPECT_EQ(rec0->Range.LayerCount, 1u);
        EXPECT_EQ(rec1->Range.LayerCount, 1u);

        // The world pass keeps the cascades alive (no PreventCulling) and
        // chains from their depth writes through the SAME resource id.
        EXPECT_FALSE(frame.Graph().IsCulled(c0.Id));
        EXPECT_FALSE(frame.Graph().IsCulled(c1.Id));
        EXPECT_LT(ScheduledIndexOf(frame.Graph(), c0.Id),
                  ScheduledIndexOf(frame.Graph(), world.Pass.Id));
        bool sawShadowRaw = false;
        for (const RenderGraph::RGBarrier& b : frame.Graph().Barriers())
            if (b.Resource == rec0->Tex && (b.SrcAccess & RenderGraph::RGAccessMask::DepthWrite) != 0 &&
                (b.DstAccess & RenderGraph::RGAccessMask::ShaderRead) != 0)
                sawShadowRaw = true;
        EXPECT_TRUE(sawShadowRaw) << "world's sampled read chains from the cascade depth writes";

        // Adoption: the feature serves the POOLED physical to its consumers.
        EXPECT_EQ(feature.GetShadowMapTexture(f.View, frame),
                  frame.PhysicalTexture(RenderGraph::RGTexture{rec0->Tex}));

        depHandle.Reset();
    }
    f.Down();
}

// The glass tint layer clears to white with alpha 0: full transmission, and no glass present to gate
// the caustic.
TEST(RenderServicesRGPassTests, GlassTintClearsToFullTransmissionWithNoGlass)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 1;
        cfg.Resolution = 256;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));
        CascadeFrameData fd{};
        fd.NumCascades = 1;
        feature.CacheFrameData(f.View, fd);

        FeatureDeclareContext ctx =
            f.Rs.MakeFeatureDeclareContext(frame, f.View, cfg.NumCascades, cfg.Resolution, nullptr, {});
        ctx.ViewNeedsCascades = true;
        ctx.HasTransmissiveCaster = true;
        ASSERT_TRUE(feature.DeclareCascadePass(frame, f.Rs, ctx, 0, "Cascade0").IsValid());
        const RenderGraph::RGPass tint = feature.DeclareTransmittancePass(
            frame, f.Rs, ctx, 0, Mathematics::Vector3(0.0f, -1.0f, 0.0f), "GlassTint0");
        ASSERT_TRUE(tint.IsValid());

        const RenderGraph::RGAttachmentRec* tintColor = nullptr;
        for (const RenderGraph::RGAttachmentRec& rec : frame.Attachments())
        {
            if (rec.Pass == tint.Id && !rec.IsDepth)
                tintColor = &rec;
        }
        ASSERT_NE(tintColor, nullptr);
        EXPECT_EQ(tintColor->Ops.Load, RenderGraph::RGLoadOp::Clear);
        EXPECT_EQ(tintColor->Ops.Clear.Color, ColorLinear(1.0f, 1.0f, 1.0f, 0.0f));

        frame.Execute();
        f.Device->WaitForIdle();
    }
    f.Down();
}

#if !defined(NDEBUG)
// PassName on a context built without the node's view declaration stops at an assert that names the fix.
TEST(RenderServicesRGPassTests, PassNameWithoutAViewDeclareAssertsWithTheFix)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);
        const FeatureDeclareContext ctx = f.Rs.MakeFeatureDeclareContext(frame, f.View, 1u, 256u, nullptr, nullptr);
        ASSERT_FALSE(ctx.HasPassNames());
        EXPECT_DEATH(ctx.PassName("Cascade0"), "call it only when HasPassNames");
        f.Device->WaitForIdle();
    }
    f.Down();
}
#endif

namespace
{

// Every 256-byte slice of the upload ring between two probes, read as a camera. RGFrame::AllocUpload<T> aligns each
// slice to 256 bytes and hands them out in order, so each camera that a declare uploads between the probes is one of
// them. A slice that holds another record reads as a camera too: a caller matches its cameras by a matrix it set.
template <typename Probe>
std::vector<CameraData> RingCamerasBetween(const Probe& firstProbe, const Probe& lastProbe)
{
    constexpr uint64_t kUploadAlignmentBytes = 256;
    std::vector<CameraData> cameras;
    const auto* ringBase = reinterpret_cast<const std::byte*>(firstProbe.Ptr);
    for (uint64_t offset = firstProbe.Offset + kUploadAlignmentBytes; offset + sizeof(CameraData) <= lastProbe.Offset;
         offset += kUploadAlignmentBytes)
    {
        CameraData camera;
        std::memcpy(&camera, ringBase + (offset - firstProbe.Offset), sizeof(CameraData));
        cameras.push_back(camera);
    }
    return cameras;
}

bool SameMatrix(const Mathematics::Matrix4x4& a, const Mathematics::Matrix4x4& b)
{
    return std::memcmp(a.Data(), b.Data(), sizeof(float) * 16) == 0;
}

// A matrix that no other upload of the frame holds: the identity with `mark` in its first element.
Mathematics::Matrix4x4 MarkedMatrix(float mark)
{
    Mathematics::Matrix4x4 matrix = Mathematics::Matrix4x4::Identity();
    matrix[0][0] = mark;
    return matrix;
}

} // namespace

// Declare gives the glass tint camera the directional light's world direction in ShadowPass.xyz, in x, y, z order.
TEST(RenderServicesRGPassTests, GlassTintCameraCarriesTheLightDirectionThatDeclareReceives)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 1;
        cfg.Resolution = 256;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));
        CascadeFrameData fd{};
        fd.NumCascades = 1;
        feature.CacheFrameData(f.View, fd);

        const Mathematics::Vector3 lightDirection(0.25f, -0.5f, 0.75f);
        FeatureDeclareContext ctx =
            f.Rs.MakeFeatureDeclareContext(frame, f.View, cfg.NumCascades, cfg.Resolution, lightDirection.v, {});
        ctx.ViewNeedsCascades = true;
        ctx.HasTransmissiveCaster = true;

        // The upload ring gives 256-aligned slices in order, so every camera that Declare uploads lies between
        // the two probes. Only the glass tint camera writes ShadowPass.xyz.
        const auto firstProbe = frame.AllocUpload<uint32_t>();
        feature.Declare(frame, f.Rs, ctx);
        const auto lastProbe = frame.AllocUpload<uint32_t>();
        ASSERT_NE(PassIdByName(frame.Graph(), "GlassTint0"), RenderGraph::kInvalidId);
        ASSERT_TRUE(firstProbe.Valid() && lastProbe.Valid());
        ASSERT_EQ(firstProbe.Buffer, lastProbe.Buffer) << "precondition: both probes are in one ring block";

        uint32_t camerasWithTheDirection = 0;
        for (const CameraData& camera : RingCamerasBetween(firstProbe, lastProbe))
        {
            if (camera.ShadowPass.x == lightDirection.x && camera.ShadowPass.y == lightDirection.y &&
                camera.ShadowPass.z == lightDirection.z)
                ++camerasWithTheDirection;
        }
        EXPECT_EQ(camerasWithTheDirection, 1u) << "the glass tint camera holds the light direction in x, y, z order";

        frame.Execute();
        f.Device->WaitForIdle();
    }
    f.Down();
}

// The cascade depth and glass tint cameras have no eye (no SetCameraEye), so their builders fill viewRel. The vertex
// stage takes the camera axes from viewRel's rotation (the billboard node, the particle quad) and the eye from its
// translation (zero for a cascade); viewRel is view.
TEST(RenderServicesRGPassTests, TheCascadeCamerasGiveTheirViewRotationInViewRel)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 1;
        cfg.Resolution = 256;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));
        CascadeFrameData fd{};
        fd.NumCascades = 1;
        fd.LightVP[0] = MarkedMatrix(3.0f);
        fd.LightVPRel[0] = MarkedMatrix(5.0f);
        feature.CacheFrameData(f.View, fd);

        FeatureDeclareContext declareContext =
            f.Rs.MakeFeatureDeclareContext(frame, f.View, cfg.NumCascades, cfg.Resolution, nullptr, {});
        declareContext.ViewNeedsCascades = true;
        declareContext.HasTransmissiveCaster = true;
        const auto firstProbe = frame.AllocUpload<uint32_t>();
        ASSERT_TRUE(feature.DeclareCascadePass(frame, f.Rs, declareContext, 0, "Cascade0").IsValid());
        const Mathematics::Vector3 lightDirection(0.0f, -1.0f, 0.0f);
        ASSERT_TRUE(
            feature.DeclareTransmittancePass(frame, f.Rs, declareContext, 0, lightDirection, "GlassTint0").IsValid());
        const auto lastProbe = frame.AllocUpload<uint32_t>();
        ASSERT_TRUE(firstProbe.Valid() && lastProbe.Valid());
        ASSERT_EQ(firstProbe.Buffer, lastProbe.Buffer) << "precondition: both probes are in one ring block";

        uint32_t cascadeCameras = 0;
        for (const CameraData& camera : RingCamerasBetween(firstProbe, lastProbe))
        {
            if (!SameMatrix(camera.viewProjRel, fd.LightVPRel[0]))
                continue;
            ++cascadeCameras;
            EXPECT_TRUE(SameMatrix(camera.viewRel, camera.view)) << "viewRel is view: the rotation, and no translation";
        }
        EXPECT_EQ(cascadeCameras, 2u) << "the cascade depth camera and the glass tint camera";

        frame.Execute();
        f.Device->WaitForIdle();
    }
    f.Down();
}

// The area shadow camera marks its distance depth with ShadowPass.w = -far plane (camera_relative.glsl takes the
// distance-depth branch for w < 0). The spot and point cameras leave w at 0 and take the projection.
TEST(RenderServicesRGPassTests, OnlyTheAreaShadowCameraMarksItsDistanceDepth)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 1;
        cfg.Resolution = 256;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        FeatureDeclareContext declareContext =
            f.Rs.MakeFeatureDeclareContext(frame, f.View, cfg.NumCascades, 128, nullptr, {});
        AreaShadowFrameInfo area{};
        area.valid = true;
        area.lightView = MarkedMatrix(2.0f);
        area.lightProj = Mathematics::Matrix4x4::Identity();
        area.lightVP = MarkedMatrix(7.0f);
        area.position = Mathematics::WorldPosition{1.0, 4.0, 2.0};
        area.farPlane = 12.5f;
        declareContext.AreaShadow = area;
        SpotShadowFrameInfo spot{};
        spot.valid = true;
        spot.lightView = MarkedMatrix(2.0f);
        spot.lightProj = Mathematics::Matrix4x4::Identity();
        spot.lightVP = MarkedMatrix(9.0f);
        spot.position = Mathematics::WorldPosition{-3.0, 5.0, 1.0};
        spot.farPlane = 20.0f;
        declareContext.SpotShadow = spot;
        PointShadowFrameInfo point{};
        point.valid = true;
        point.lightProj = Mathematics::Matrix4x4::Identity();
        for (uint32_t face = 0; face < kPointShadowFaceCount; ++face)
        {
            point.lightView[face] = MarkedMatrix(2.0f);
            point.lightVP[face] = MarkedMatrix(11.0f + static_cast<float>(face));
        }
        point.position = Mathematics::WorldPosition{0.0, 3.0, -4.0};
        point.farPlane = 15.0f;
        point.shadowSlot = 0;
        point.tileResolution = kPointAtlasTileResolution;
        declareContext.PointShadows = {point};
        declareContext.PointShadowBudget = 1;

        const auto firstProbe = frame.AllocUpload<uint32_t>();
        ASSERT_TRUE(feature.DeclareAreaPass(frame, f.Rs, declareContext).IsValid());
        ASSERT_TRUE(feature.DeclareSpotPass(frame, f.Rs, declareContext).IsValid());
        feature.DeclarePointPasses(frame, f.Rs, declareContext);
        const auto lastProbe = frame.AllocUpload<uint32_t>();
        ASSERT_TRUE(firstProbe.Valid() && lastProbe.Valid());
        ASSERT_EQ(firstProbe.Buffer, lastProbe.Buffer) << "precondition: both probes are in one ring block";

        uint32_t areaCameras = 0;
        uint32_t spotCameras = 0;
        uint32_t pointCameras = 0;
        for (const CameraData& camera : RingCamerasBetween(firstProbe, lastProbe))
        {
            if (SameMatrix(camera.viewProj, area.lightVP))
            {
                ++areaCameras;
                EXPECT_EQ(camera.ShadowPass.w, -area.farPlane) << "the area camera marks its distance depth";
            }
            else if (SameMatrix(camera.viewProj, spot.lightVP))
            {
                ++spotCameras;
                EXPECT_EQ(camera.ShadowPass.w, 0.0f) << "the spot camera takes the projection";
            }
            else
            {
                for (uint32_t face = 0; face < kPointShadowFaceCount; ++face)
                {
                    if (!SameMatrix(camera.viewProj, point.lightVP[face]))
                        continue;
                    ++pointCameras;
                    EXPECT_EQ(camera.ShadowPass.w, 0.0f) << "point face " << face << " takes the projection";
                }
            }
        }
        EXPECT_EQ(areaCameras, 1u);
        EXPECT_EQ(spotCameras, 1u);
        EXPECT_EQ(pointCameras, kPointShadowFaceCount);

        frame.Execute();
        f.Device->WaitForIdle();
    }
    f.Down();
}

namespace
{
// The physicals one frame gives a view: its shadow array and, when the view keeps one, its static layer.
struct ShadowPhysicals
{
    TextureHandle Array;
    TextureHandle StaticLayer;
};

// Declares the two cascades of `view` and copies the last cascade's layer out, as a static layer capture does.
ShadowPhysicals DeclareCascadesAndCopyTheLastLayer(RsFixture& f, ShadowMapRenderFeature& feature,
                                                   RenderGraph::RGFrame& frame, ViewId view,
                                                   const CascadedShadowConfig& cfg, const char* targetName)
{
    FeatureDeclareContext ctx =
        f.Rs.MakeFeatureDeclareContext(frame, view, cfg.NumCascades, cfg.Resolution, nullptr, {});
    ctx.ViewNeedsCascades = true;
    for (uint32_t c = 0; c < cfg.NumCascades; ++c)
        EXPECT_TRUE(feature.DeclareCascadePass(frame, f.Rs, ctx, c, c == 0 ? "Cascade0" : "Cascade1").IsValid());
    const RenderGraph::RGTexture array = f.Rs.GetShadowMapArrayRG(frame, view);
    TextureDesc targetDesc = DepthTargetDesc();
    targetDesc.width = cfg.Resolution;
    targetDesc.height = cfg.Resolution;
    targetDesc.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::TransferDst);
    const RenderGraph::RGTexture target = frame.CreateTexture(targetName, targetDesc);
    const uint32_t lastLayer = cfg.NumCascades - 1;
    frame.AddPass(
        "KeptLayerTest.Copy", 0,
        [&](RenderGraph::RGPassBuilder& p)
        {
            p.Read(array, RenderGraph::RGTextureRead::CopySrc,
                   RenderGraph::RGRange{.BaseLayer = lastLayer, .LayerCount = 1});
            p.Write(target, RenderGraph::RGTextureWrite::CopyDst);
            p.PreventCulling();
        },
        [array, target, lastLayer](RenderGraph::RGContext& c)
        { c.Cmd->CopyTextureLayer(c.GetTexture(array), lastLayer, c.GetTexture(target), 0); });
    const RenderGraph::RGTexture staticLayer =
        ShadowMapRenderFeatureTestAccess::StaticCasterLayer(feature, frame, view).Texture;
    return {frame.PhysicalTexture(array),
            staticLayer.IsValid() ? frame.PhysicalTexture(staticLayer) : TextureHandle{}};
}
} // namespace

// A view that keeps a static layer gets it from its kept cascade's declare, and the array states the transfer usage
// the layer copies need, so a copy frame does not widen (reallocate) it. A second game view in one frame gets its
// own layer, the same physical on each frame. A probe view gets neither.
TEST(RenderServicesRGPassTests, AViewThatKeepsAStaticLayerGetsItAndATransferArray)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));
        const CameraId probeCam = f.Rs.Views().AllocateCamera("KeptLayerProbeCam");
        const ViewId probe = f.Rs.Views().AllocateView("KeptLayerProbe", probeCam, ViewPurpose::UtilityCapture);
        const CameraId splitCam = f.Rs.Views().AllocateCamera("KeptLayerSplitCam");
        const ViewId split = f.Rs.Views().AllocateView("KeptLayerSplit", splitCam);

        ShadowPhysicals kept[2]{};
        ShadowPhysicals splits[2]{};
        ShadowPhysicals probes[2]{};
        for (uint64_t n = 0; n < 2; ++n)
        {
            frame.BeginFrame(n);
            f.Rs.BeginWorldDrawFrame();
            f.Rs.BuildWorldBatchKeys();
            CascadeFrameData fd{};
            fd.NumCascades = cfg.NumCascades;
            feature.CacheFrameData(f.View, fd);
            feature.CacheFrameData(split, fd);
            feature.CacheFrameData(probe, fd);
            kept[n] = DeclareCascadesAndCopyTheLastLayer(f, feature, frame, f.View, cfg, "KeptLayerTest.Kept");
            splits[n] = DeclareCascadesAndCopyTheLastLayer(f, feature, frame, split, cfg, "KeptLayerTest.Split");
            probes[n] = DeclareCascadesAndCopyTheLastLayer(f, feature, frame, probe, cfg, "KeptLayerTest.Probe");
            if (n == 0)
            {
                const ShadowMapRenderFeature::StaticCasterLayerRG layer =
                    ShadowMapRenderFeatureTestAccess::StaticCasterLayer(feature, frame, f.View);
                ASSERT_TRUE(layer.Texture.IsValid());
                EXPECT_TRUE(layer.Fresh);
                const RenderGraph::RGResourceDesc& desc = frame.Graph().ResourceDesc(layer.Texture.Id);
                EXPECT_EQ(desc.Width, cfg.Resolution);
                EXPECT_EQ(desc.Height, cfg.Resolution);
                EXPECT_EQ(desc.ArrayLayers, cfg.NumCascades) << "one static layer per cascade";
                EXPECT_EQ(desc.Format, static_cast<uint32_t>(TextureFormat::D32_FLOAT));
            }
            frame.Execute();
            f.Device->WaitForIdle();
        }
        EXPECT_TRUE(kept[0].StaticLayer.IsValid());
        EXPECT_EQ(kept[1].StaticLayer, kept[0].StaticLayer);
        EXPECT_EQ(kept[1].Array, kept[0].Array) << "the kept view's array states its transfer usage";
        EXPECT_TRUE(splits[0].StaticLayer.IsValid());
        EXPECT_NE(splits[0].StaticLayer, kept[0].StaticLayer) << "each kept view imports its own static layer";
        EXPECT_EQ(splits[1].StaticLayer, splits[0].StaticLayer);
        EXPECT_FALSE(probes[0].StaticLayer.IsValid());
        EXPECT_FALSE(probes[1].StaticLayer.IsValid());
        EXPECT_NE(probes[1].Array, probes[0].Array) << "the probe's array gains transfer usage only from a copy";
    }
    f.Down();
}

namespace
{
// The scheduled passes whose name starts with `prefix`, in schedule order. A depth pass names its load op.
std::vector<std::string> ScheduledPassesNamed(RenderGraph::RGFrame& frame, const std::string& prefix)
{
    std::vector<std::string> names;
    for (const RenderGraph::RGPassId pass : frame.Graph().ScheduledOrder())
    {
        std::string name = frame.Graph().PassName(pass);
        if (name.rfind(prefix, 0) != 0)
            continue;
        for (const RenderGraph::RGAttachmentRec& rec : frame.Attachments())
            if (rec.Pass == pass && rec.IsDepth)
                name += rec.Ops.Load == RenderGraph::RGLoadOp::Clear ? " clear" : " load";
        names.push_back(std::move(name));
    }
    return names;
}

// Use full pipeline names so inline string storage cannot hide allocations on a restore.
const std::string kKeptName = "Pipeline.ForwardPlus.Shadows.View1.Cascade1";
const std::string kNearName = "Pipeline.ForwardPlus.Shadows.View1.Cascade0";
const std::vector<std::string> kKeptFull{kKeptName + " clear"};
const std::vector<std::string> kKeptCapture{kKeptName + " clear", kKeptName + ".StaticCapture", kKeptName + ".Dynamic load"};
const std::vector<std::string> kKeptRestore{kKeptName + ".StaticRestore", kKeptName + ".Dynamic load"};
const std::vector<std::string> kNearFull{kNearName + " clear"};
const std::vector<std::string> kNearCapture{kNearName + " clear", kNearName + ".StaticCapture", kNearName + ".Dynamic load"};
const std::vector<std::string> kNearRestore{kNearName + ".StaticRestore", kNearName + ".Dynamic load"};

enum class KeptFrameChange : uint8_t
{
    SkinPose,  // a pose that no extraction names: only the dynamic casters changed
    AnyCaster, // every caster can have changed, also a static one
};

// One frame of the fixture view's two cascades under `change`. `keepBeforeDeclare` sets the keep switch after the
// frame began, before the cascades declare. `sunSteps` moves the fit of both cascades. Returns cascade 1's scheduled
// passes; `otherCascade` gets cascade 0's.
std::vector<std::string> RunKeptCascadeFrame(RsFixture& f, ShadowMapRenderFeature& feature, RenderGraph::RGFrame& frame,
                                             const CascadedShadowConfig& cfg, uint64_t n,
                                             KeptFrameChange change, std::vector<std::string>& otherCascade,
                                             std::optional<bool> keepBeforeDeclare = std::nullopt,
                                             uint64_t* requests = nullptr, uint32_t sunSteps = 0)
{
    frame.BeginFrame(n);
    const uint64_t worldId = f.Rs.Views().FindViewDesc(f.View)->worldId;
    if (change == KeptFrameChange::SkinPose)
        f.Rs.NotifySkinPaletteContentChanged(worldId);
    else
        f.Rs.NotifyShadowCasterContentChanged(worldId, {}, ShadowCasterChangeScope::Unbounded);
    f.Rs.BeginWorldDrawFrame();
    f.Rs.BuildWorldBatchKeys();
    CascadeFrameData fd{};
    fd.NumCascades = cfg.NumCascades;
    for (uint32_t c = 0; c < cfg.NumCascades; ++c)
    {
        fd.LightVP[c].Data()[12] = static_cast<float>(sunSteps);
        fd.LightVPRel[c].Data()[12] = static_cast<float>(sunSteps);
    }
    feature.CacheFrameData(f.View, fd);
    if (keepBeforeDeclare)
        ShadowMapRenderFeatureTestAccess::SetKeepStaticCasterLayers(feature, *keepBeforeDeclare);
    FeatureDeclareContext ctx =
        f.Rs.MakeFeatureDeclareContext(frame, f.View, cfg.NumCascades, cfg.Resolution, nullptr, {});
    ctx.ViewNeedsCascades = true;
    const Memory::AllocationCountScope declare(Memory::CountWindow::ThisThread);
    const auto nearPass = feature.DeclareCascadePass(frame, f.Rs, ctx, 0, kNearName.c_str());
    const auto keptPass = feature.DeclareCascadePass(frame, f.Rs, ctx, 1, kKeptName.c_str());
    if (requests)
        *requests = declare.Count();
    EXPECT_TRUE(nearPass.IsValid());
    EXPECT_TRUE(keptPass.IsValid());
    frame.Execute();
    f.Device->WaitForIdle();
    otherCascade = ScheduledPassesNamed(frame, kNearName);
    return ScheduledPassesNamed(frame, kKeptName);
}

// The bytes of the pool's texture `name`, or 0 when the pool holds no such texture.
uint64_t PoolTextureBytes(const RenderGraph::RGResourcePool& pool, const std::string& name)
{
    uint64_t bytes = 0;
    pool.ForEachEntry(
        [&](const RenderGraph::RGResourcePool::EntryInfo& entry)
        {
            if (entry.IsTexture && name == entry.Name)
                bytes = entry.Bytes;
        });
    return bytes;
}
} // namespace

// Every cascade draws in full until its static key holds, then captures (static casters, the copy out, the dynamic
// casters) on a frame of its own, then restores (the copy in, the dynamic casters). A static caster change returns
// every cascade to full.
TEST(RenderServicesRGPassTests, EveryCascadeCapturesOnAFrameOfItsOwnThenRestoresItsStaticLayer)
{
    RsFixture f;
    // ShadowMapArray.View1000 exceeds the inline string capacity on both Mac and Windows.
    constexpr ViewId kLongViewId = 1000;
    ViewRegistryTestAccess::SetNextViewId(f.Rs.Views(), kLongViewId);
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_EQ(f.View, kLongViewId);
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        // Only dynamic casters move: from frame 2 on, each hold outlived every hold before it, so both can capture. One
        // capture per view per frame: cascade 0 declares first and captures on frame 2, cascade 1 on frame 3.
        using Names = std::vector<std::string>;
        const std::pair<Names, Names> expected[] = {{kNearFull, kKeptFull},
                                                    {kNearFull, kKeptFull},
                                                    {kNearCapture, kKeptFull},
                                                    {kNearRestore, kKeptCapture},
                                                    {kNearRestore, kKeptRestore}};
        Names otherCascade;
        for (uint64_t n = 0; n < std::size(expected); ++n)
        {
            EXPECT_EQ(RunKeptCascadeFrame(f, feature, frame, cfg, n, KeptFrameChange::SkinPose,
                                          otherCascade),
                      expected[n].second)
                << "frame " << n;
            EXPECT_EQ(otherCascade, expected[n].first) << "frame " << n;
        }
        uint64_t requests = 0;
        EXPECT_EQ(RunKeptCascadeFrame(f, feature, frame, cfg, std::size(expected),
                                      KeptFrameChange::SkinPose, otherCascade, std::nullopt, &requests),
                  kKeptRestore);
        EXPECT_EQ(otherCascade, kNearRestore);
        if (Memory::Testing::kEngineAllocationsCounted)
            EXPECT_EQ(requests, 0u) << "declaring two warm cascade restores";
        EXPECT_EQ(RunKeptCascadeFrame(f, feature, frame, cfg, std::size(expected) + 1, KeptFrameChange::AnyCaster,
                                      otherCascade),
                  kKeptFull)
            << "a static caster change drops every static layer";
        EXPECT_EQ(otherCascade, kNearFull);
    }
    f.Down();
}

// A sun step drops every layer on its frame. The scatter of that frame splits by class, so the first cascade captures
// on it. The other cascade captures on the frame after.
TEST(RenderServicesRGPassTests, TheFrameOfASunStepCapturesWithBothClassRanges)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        using Names = std::vector<std::string>;
        struct Expected
        {
            uint32_t SunSteps;
            Names Near;
            Names Kept;
        };
        const Expected expected[] = {{0, kNearFull, kKeptFull},       {0, kNearFull, kKeptFull},
                                     {0, kNearCapture, kKeptFull},    {0, kNearRestore, kKeptCapture},
                                     {0, kNearRestore, kKeptRestore}, {1, kNearCapture, kKeptFull},
                                     {1, kNearRestore, kKeptCapture}, {1, kNearRestore, kKeptRestore}};
        const auto& view = *f.Rs.Views().FindViewDesc(f.View);
        Names otherCascade;
        for (uint64_t n = 0; n < std::size(expected); ++n)
        {
            EXPECT_EQ(RunKeptCascadeFrame(f, feature, frame, cfg, n, KeptFrameChange::SkinPose,
                                          otherCascade, std::nullopt, nullptr, expected[n].SunSteps),
                      expected[n].Kept)
                << "frame " << n;
            EXPECT_EQ(otherCascade, expected[n].Near) << "frame " << n;
            if (n == 4)
                EXPECT_TRUE(feature.NeedsCasterClassRanges(view, 0)) << "the scatter of the step splits by class";
            if (n == 5)
                EXPECT_TRUE(feature.NeedsCasterClassRanges(view, 1)) << "the scatter after the step splits by class";
        }
    }
    f.Down();
}

// A view with contributor depth commands keeps its static layers too: the contributors draw in the dynamic pass, so
// the cascades capture and restore as a view without contributors does, and a warm restore declares with no allocation.
TEST(RenderServicesRGPassTests, CascadesWithContributorCommandsCaptureAndRestoreTheirStaticLayers)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        using Names = std::vector<std::string>;
        const std::pair<Names, Names> expected[] = {{kNearFull, kKeptFull},
                                                    {kNearFull, kKeptFull},
                                                    {kNearCapture, kKeptFull},
                                                    {kNearRestore, kKeptCapture},
                                                    {kNearRestore, kKeptRestore}};
        // A depth producer emits one contributor command into the view's cascades on every frame.
        auto contributor = f.Rs.RegisterDepthEmit(
            [&](DepthEmitContext& ctx, DepthPassType passType)
            {
                if (ctx.ViewId == f.View && passType == DepthPassType::ShadowCascade)
                    ctx.Services->EmitDepthCommand(ctx.ViewId, passType, DrawCommand{});
            });
        Names otherCascade;
        for (uint64_t n = 0; n < std::size(expected); ++n)
        {
            EXPECT_EQ(RunKeptCascadeFrame(f, feature, frame, cfg, n, KeptFrameChange::SkinPose,
                                          otherCascade),
                      expected[n].second)
                << "frame " << n;
            EXPECT_EQ(otherCascade, expected[n].first) << "frame " << n;
            EXPECT_TRUE(f.Rs.HasDepthCommands(f.View, DepthPassType::ShadowCascade)) << "frame " << n;
        }
        uint64_t requests = 0;
        EXPECT_EQ(RunKeptCascadeFrame(f, feature, frame, cfg, std::size(expected),
                                      KeptFrameChange::SkinPose, otherCascade, std::nullopt, &requests),
                  kKeptRestore);
        EXPECT_EQ(otherCascade, kNearRestore);
        if (Memory::Testing::kEngineAllocationsCounted)
            EXPECT_EQ(requests, 0u) << "declaring two warm cascade restores with contributor commands";
        contributor.Reset();
    }
    f.Down();
}

// The keep switch can change inside a frame, after the frame began and before the cascades declare. A frame with
// the switch off draws in full. After the switch is on again, no layer kept before the change is restored: the
// cascade draws in full on that frame, captures on the next one, then restores.
TEST(RenderServicesRGPassTests, AKeepSwitchChangeInsideAFrameRestoresNoEarlierLayer)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        struct KeptFrame
        {
            std::optional<bool> KeepBeforeDeclare;
            const std::vector<std::string>& Expected;
        };
        // Cascade 0 declares first and takes each frame on which both may capture (frames 2 and 7).
        const KeptFrame frames[] = {{std::nullopt, kKeptFull},    {std::nullopt, kKeptFull},
                                    {std::nullopt, kKeptFull},    {std::nullopt, kKeptCapture},
                                    {false, kKeptFull},           {false, kKeptFull},
                                    {true, kKeptFull},            {std::nullopt, kKeptFull},
                                    {std::nullopt, kKeptCapture}, {std::nullopt, kKeptRestore}};
        std::vector<std::string> otherCascade;
        for (uint64_t n = 0; n < std::size(frames); ++n)
            EXPECT_EQ(RunKeptCascadeFrame(f, feature, frame, cfg, n, KeptFrameChange::SkinPose,
                                          otherCascade, frames[n].KeepBeforeDeclare),
                      frames[n].Expected)
                << "frame " << n;
    }
    f.Down();
}

// After a long pause the pool frees the view's array and static layer. The resumed cascades draw in full until their
// static content holds again, then capture into the new layer.
TEST(RenderServicesRGPassTests, AKeptLayerThePoolFreesStartsTheHoldOver)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        using Names = std::vector<std::string>;
        constexpr KeptFrameChange kDynamic = KeptFrameChange::SkinPose;
        struct KeptFrame
        {
            const Names& Near;
            const Names& Kept;
        };
        // One capture per view per frame: cascade 0 on the third frame, cascade 1 on the fourth.
        const KeptFrame expected[] = {{kNearFull, kKeptFull},
                                      {kNearFull, kKeptFull},
                                      {kNearCapture, kKeptFull},
                                      {kNearRestore, kKeptCapture}};
        Names otherCascade;
        uint64_t n = 0;
        for (; n < std::size(expected); ++n)
        {
            EXPECT_EQ(RunKeptCascadeFrame(f, feature, frame, cfg, n, kDynamic, otherCascade), expected[n].Kept)
                << "frame " << n;
            EXPECT_EQ(otherCascade, expected[n].Near) << "frame " << n;
        }
        const TextureHandle firstArray = feature.GetShadowMapTexture(f.View, frame);

        // A frame without shadows past the idle limit frees the array and the layer.
        n += RenderGraph::RGFrame::kPersistentMaxIdleFrames;
        frame.BeginFrame(n);
        RenderGraph::RGTexture color = frame.ImportPersistentTexture("KeptAgeOut.Color", ColorTargetDesc());
        frame.AddPass("Anchor", 0,
                      [&](RenderGraph::RGPassBuilder& p)
                      { p.AttachColor(0, color, {.Load = RenderGraph::RGLoadOp::Clear}); },
                      [](RenderGraph::RGContext&) {});
        frame.MarkOutput(color);
        frame.Execute();
        f.Device->WaitForIdle();

        for (size_t i = 0; i < std::size(expected); ++i)
        {
            EXPECT_EQ(RunKeptCascadeFrame(f, feature, frame, cfg, ++n, kDynamic, otherCascade), expected[i].Kept)
                << "resumed frame " << i;
            EXPECT_EQ(otherCascade, expected[i].Near) << "resumed frame " << i;
            if (i == 0)
            {
                ASSERT_NE(feature.GetShadowMapTexture(f.View, frame), firstArray)
                    << "precondition: the import after the pause makes a new array";
            }
        }
    }
    f.Down();
}

// A released view's static caster layers, one layer per cascade, stay in the pool until its idle limit. No frame
// imports them again (view ids are not reused), so the pool frees the whole array.
TEST(RenderServicesRGPassTests, AReleasedViewsStaticLayersAreFreedByThePool)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        const std::string layersName = "ShadowStaticLayers.View" + std::to_string(static_cast<uint32_t>(f.View));

        // Cascade 0 captures on frame 2, so the view's layers are in the pool.
        std::vector<std::string> otherCascade;
        uint64_t n = 0;
        for (; n < 3; ++n)
            RunKeptCascadeFrame(f, feature, frame, cfg, n, KeptFrameChange::SkinPose, otherCascade);
        ASSERT_EQ(PoolTextureBytes(pools.Persistent, layersName),
                  uint64_t{cfg.NumCascades} * cfg.Resolution * cfg.Resolution * 4u)
            << "precondition: the kept view holds one D32 layer per cascade";

        ASSERT_TRUE(f.Rs.Views().ReleaseView(f.View));
        // A frame of other work past the idle limit.
        n += RenderGraph::RGFrame::kPersistentMaxIdleFrames;
        frame.BeginFrame(n);
        RenderGraph::RGTexture color = frame.ImportPersistentTexture("ReleasedLayers.Color", ColorTargetDesc());
        frame.AddPass("Anchor", 0,
                      [&](RenderGraph::RGPassBuilder& p)
                      { p.AttachColor(0, color, {.Load = RenderGraph::RGLoadOp::Clear}); },
                      [](RenderGraph::RGContext&) {});
        frame.MarkOutput(color);
        frame.Execute();
        f.Device->WaitForIdle();
        EXPECT_EQ(PoolTextureBytes(pools.Persistent, layersName), 0u) << "the pool freed the released view's layers";
    }
    f.Down();
}

// The kinds that never keep a static layer: a probe or on-demand view, a resolution above 4096, the keep switch
// off, and a device without the layer copy (supportsTextureLayerCopy) or the GPU-driven path (the compatibility
// profile, WebGPU).
TEST(RenderServicesRGPassTests, OnlyAGpuDrivenDeviceWithTheLayerCopyKeepsAStaticLayerUpTo4096)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    CascadedShadowConfig cfg{};
    cfg.NumCascades = 4;
    cfg.Resolution = ShadowMapRenderFeature::kMaxStaticCasterLayerResolution;
    {
        ShadowMapRenderFeature feature;
        ASSERT_TRUE(feature.Initialize(device.get(), cfg));
        EXPECT_TRUE(device->GetCapabilities().supportsTextureLayerCopy) << "Vulkan and Metal copy one layer";
        const ViewDesc game{};
        ViewDesc probe{};
        probe.purpose = ViewPurpose::UtilityCapture;
        ViewDesc onDemand{};
        onDemand.participation = ViewParticipation::OnDemand;
        EXPECT_TRUE(feature.ViewKeepsStaticCasterLayer(game)) << "the keep switch is on by default";
        ShadowMapRenderFeatureTestAccess::SetKeepStaticCasterLayers(feature, false);
        EXPECT_FALSE(feature.ViewKeepsStaticCasterLayer(game)) << "the keep switch is off";
        ShadowMapRenderFeatureTestAccess::SetKeepStaticCasterLayers(feature, true);
        EXPECT_TRUE(feature.ViewKeepsStaticCasterLayer(game));
        EXPECT_FALSE(feature.ViewKeepsStaticCasterLayer(probe));
        EXPECT_FALSE(feature.ViewKeepsStaticCasterLayer(onDemand));
        feature.SetResolution(2 * ShadowMapRenderFeature::kMaxStaticCasterLayerResolution);
        EXPECT_FALSE(feature.ViewKeepsStaticCasterLayer(game));
    }

    const auto keepsOn = [&cfg](Rendering::IDevice& other)
    {
        ShadowMapRenderFeature otherFeature;
        return otherFeature.Initialize(&other, cfg) && otherFeature.ViewKeepsStaticCasterLayer(ViewDesc{});
    };
#ifdef _WIN32
    _putenv_s("GE_FORCE_COMPAT", "1");
    auto compat = CreateVulkanDeviceFast();
    _putenv_s("GE_FORCE_COMPAT", "");
#else
    setenv("GE_FORCE_COMPAT", "1", 1);
    auto compat = CreateVulkanDeviceFast();
    unsetenv("GE_FORCE_COMPAT");
#endif
    ASSERT_TRUE(compat);
    EXPECT_FALSE(keepsOn(*compat)) << "the compatibility profile";
    compat->Shutdown();

    DeviceDesc webGpuDesc{};
    webGpuDesc.preferredAPI = GraphicsAPI::WebGPU;
    webGpuDesc.enableSwapchain = false;
    auto webGpu = DeviceFactory::CreateDevice(webGpuDesc);
    if (webGpu && webGpu->Initialize(webGpuDesc) && webGpu->GetAPI() == GraphicsAPI::WebGPU)
    {
        EXPECT_FALSE(keepsOn(*webGpu)) << "WebGPU";
        webGpu->Shutdown();
    }
    device->Shutdown();
}

// A pooled-physical change on a later frame (a first adopt has nothing to drop).
// The node caches the frame's cascade fit before the arm imports and adopts, and
// the adopt keeps that fit, so every cascade renders into the new physical then.
TEST(RenderServicesRGPassTests, CascadeArmRendersIntoANewPooledPhysicalOnTheChangeFrame)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        auto depHandle = f.Rs.RegisterDepthEmit(
            [&](DepthEmitContext& ctx, DepthPassType passType)
            {
                if (ctx.ViewId == f.View && passType == DepthPassType::ShadowCascade)
                    ctx.Services->EmitDepthCommand(ctx.ViewId, passType, DrawCommand{});
            });

        RenderGraph::RGPass cascades[2]{};
        auto runFrame = [&](uint64_t n)
        {
            frame.BeginFrame(n);
            f.Rs.BeginWorldDrawFrame();
            f.Rs.BuildWorldBatchKeys();
            CascadeFrameData fd{};
            fd.NumCascades = 2;
            feature.CacheFrameData(f.View, fd);
            const FeatureDeclareContext ctx = f.Rs.MakeFeatureDeclareContext(
                frame, f.View, cfg.NumCascades, cfg.Resolution, nullptr, {});
            cascades[0] = feature.DeclareCascadePass(frame, f.Rs, ctx, 0, "C0");
            cascades[1] = feature.DeclareCascadePass(frame, f.Rs, ctx, 1, "C1");
            RenderGraph::RGTexture color = frame.ImportPersistentTexture("F3.Color", ColorTargetDesc());
            frame.AddPass("Anchor", 0,
                          [&](RenderGraph::RGPassBuilder& p)
                          { p.AttachColor(0, color, {.Load = RenderGraph::RGLoadOp::Clear}); },
                          [](RenderGraph::RGContext&) {});
            frame.MarkOutput(color);
            frame.Execute();
            f.Device->WaitForIdle();
        };

        runFrame(0);
        ASSERT_TRUE(cascades[0].IsValid() && cascades[1].IsValid());

        // Plant a different physical on the feature, so the next frame's adopt
        // sees a change, as after a pool realloc or an idle-array age-out.
        TextureDesc otherDesc = DepthTargetDesc();
        otherDesc.arrayLayers = 2;
        const TextureHandle otherTex = f.Device->CreateTexture(otherDesc);
        ASSERT_TRUE(otherTex.IsValid());
        feature.AdoptPooledShadowMap(f.View, otherTex, f.Rs, frame);

        runFrame(1);
        const TextureHandle adopted = feature.GetShadowMapTexture(f.View, frame);
        ASSERT_TRUE(adopted.IsValid());
        ASSERT_NE(adopted, otherTex) << "precondition: the change frame adopts a new physical";
        for (uint32_t c = 0; c < 2; ++c)
        {
            ASSERT_TRUE(cascades[c].IsValid()) << "cascade " << c << " skipped on the change frame";
            const RenderGraph::RGAttachmentRec* rec = nullptr;
            for (const auto& r : frame.Attachments())
                if (r.Pass == cascades[c].Id)
                    rec = &r;
            ASSERT_NE(rec, nullptr);
            EXPECT_EQ(frame.PhysicalTexture(RenderGraph::RGTexture{rec->Tex}), adopted)
                << "cascade " << c << " writes the physical the feature serves";
        }

        depHandle.Reset();
        f.Device->DestroyTexture(otherTex);
    }
    f.Down();
}

// A long pause: no frame imports the view's cascade array, so the pool frees it
// after kPersistentMaxIdleFrames. The next import makes a new array, and every
// cascade must render into it then, or the frame publishes 0 cascades (fully lit).
TEST(RenderServicesRGPassTests, CascadesRenderOnTheFrameAfterThePoolFreesAnIdleArray)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        auto depHandle = f.Rs.RegisterDepthEmit(
            [&](DepthEmitContext& ctx, DepthPassType passType)
            {
                if (ctx.ViewId == f.View && passType == DepthPassType::ShadowCascade)
                    ctx.Services->EmitDepthCommand(ctx.ViewId, passType, DrawCommand{});
            });

        struct FrameResult
        {
            TextureHandle Array;
            uint32_t CascadesOnArray = 0;
            float PublishedCascades = 0.0f;
        };
        const Mathematics::Vector3 lightDirection(0.0f, -1.0f, 0.0f);
        // A frame with shadows runs ShadowMapNode's order: fit cached, Declare, ShadowData.
        auto runFrame = [&](uint64_t n, bool shadows)
        {
            FrameResult result{};
            frame.BeginFrame(n);
            if (shadows)
            {
                f.Rs.BeginWorldDrawFrame();
                f.Rs.BuildWorldBatchKeys();
                CascadeFrameData fd{};
                fd.NumCascades = cfg.NumCascades;
                feature.CacheFrameData(f.View, fd);
                const FeatureDeclareContext ctx = f.Rs.MakeFeatureDeclareContext(
                    frame, f.View, cfg.NumCascades, cfg.Resolution, lightDirection.v, {});
                feature.Declare(frame, f.Rs, ctx);
                ShadowDataGPU data{};
                feature.BuildShadowDataGPU(fd, f.View, f.Rs, frame, static_cast<uint32_t>(n), data);
                result.PublishedCascades = data.shadowParams[2];
            }
            RenderGraph::RGTexture color = frame.ImportPersistentTexture("AgeOut.Color", ColorTargetDesc());
            frame.AddPass("Anchor", 0,
                          [&](RenderGraph::RGPassBuilder& p)
                          { p.AttachColor(0, color, {.Load = RenderGraph::RGLoadOp::Clear}); },
                          [](RenderGraph::RGContext&) {});
            frame.MarkOutput(color);
            frame.Execute();
            f.Device->WaitForIdle();
            if (shadows)
            {
                result.Array = feature.GetShadowMapTexture(f.View, frame);
                for (const auto& r : frame.Attachments())
                    if (frame.PhysicalTexture(RenderGraph::RGTexture{r.Tex}) == result.Array)
                        ++result.CascadesOnArray;
            }
            return result;
        };

        const FrameResult first = runFrame(0, true);
        ASSERT_TRUE(first.Array.IsValid());
        ASSERT_EQ(first.CascadesOnArray, cfg.NumCascades);

        // The pool frees the array at the end of the first frame that has gone
        // more than kPersistentMaxIdleFrames frames without an import.
        constexpr uint64_t kIdle = RenderGraph::RGFrame::kPersistentMaxIdleFrames;
        runFrame(kIdle + 1, false);
        const FrameResult resumed = runFrame(kIdle + 2, true);
        ASSERT_TRUE(resumed.Array.IsValid());
        ASSERT_NE(resumed.Array, first.Array) << "precondition: the import after the age-out makes a new array";
        EXPECT_EQ(resumed.CascadesOnArray, cfg.NumCascades) << "every cascade renders into the new array";
        EXPECT_EQ(resumed.PublishedCascades, static_cast<float>(cfg.NumCascades))
            << "a frame that publishes 0 cascades is drawn fully lit";

        depHandle.Reset();
    }
    f.Down();
}

// The cascade-lifetime guard. All three import sites are gated on
// ViewNeedsCascades, so a view whose casters go away stops re-adopting while the
// render-graph pool goes on to free the physical it last adopted. Nothing about
// the handle changes when that happens — TextureHandle::IsValid() is an id != 0
// test, not a liveness test — so an unguarded cache serves a dead handle to the
// world pass's binding table for as long as the view keeps rendering.
//
// The frame stamp is what makes the absence observable: the feature serves the
// physical only to the frame it was adopted for. This drives the real declare
// path (so the adopt is genuine, not planted) and then destroys the physical
// underneath the feature to make the staleness concrete.
TEST(RenderServicesRGPassTests, CascadeHandleGoesStaleWhenTheArmStopsImporting)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        auto depHandle = f.Rs.RegisterDepthEmit(
            [&](DepthEmitContext& ctx, DepthPassType passType)
            {
                if (ctx.ViewId == f.View && passType == DepthPassType::ShadowCascade)
                    ctx.Services->EmitDepthCommand(ctx.ViewId, passType, DrawCommand{});
            });

        // Frame 0: a caster exists, so the arm imports and adopts.
        frame.BeginFrame(0);
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        CascadeFrameData fd{};
        fd.NumCascades = 2;
        feature.CacheFrameData(f.View, fd);
        const FeatureDeclareContext ctx0 = f.Rs.MakeFeatureDeclareContext(
            frame, f.View, cfg.NumCascades, cfg.Resolution, nullptr, {});
        ASSERT_TRUE(feature.DeclareCascadePass(frame, f.Rs, ctx0, 0, "Stale.C0").IsValid());

        const TextureHandle adopted = feature.GetShadowMapTexture(f.View, frame);
        ASSERT_TRUE(adopted.IsValid()) << "the arm's adopt must serve the pooled physical";

        // Casters gone: ViewNeedsCascades is false next frame, so nothing
        // imports and nothing re-adopts.
        depHandle.Reset();

        frame.BeginFrame(1);
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        const FeatureDeclareContext ctx1 = f.Rs.MakeFeatureDeclareContext(
            frame, f.View, cfg.NumCascades, cfg.Resolution, nullptr, {});
        EXPECT_FALSE(feature.DeclareCascadePass(frame, f.Rs, ctx1, 0, "Stale.C1").IsValid())
            << "sanity: with no casters the arm must decline (so it never re-adopts)";

        // Make the staleness real: the pool frees an idle persistent physical on
        // exactly this schedule. The handle id is unchanged and still reads
        // IsValid(); only the image is gone.
        f.Device->DestroyTexture(adopted);
        EXPECT_TRUE(adopted.IsValid())
            << "IsValid() is an id test — a destroyed texture's handle still passes it, which is "
               "precisely why the frame stamp and not IsValid() has to be the liveness test";

        EXPECT_FALSE(feature.GetShadowMapTexture(f.View, frame).IsValid())
            << "a handle adopted for an EARLIER frame must be reported absent, so the world pass "
               "binds its typed fallback instead of a freed image";
    }
    f.Down();
}

// B3: the PCSS bindless cache-hit path is guarded too.
//
// EnsurePcssBindlessTextures memoises per view, and the memoised indices name
// single-layer VIEWS OF the adopted physical. Checking liveness only where a
// fresh registration reads the handle would leave the early-out serving those
// stale slots on exactly the frames the guard exists for — the blocker search
// would texelFetch through views of a freed image.
TEST(RenderServicesRGPassTests, PcssBindlessCacheHitIsFrameGuardedToo)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        if (!f.Rs.Textures().IsBindlessEnabled())
            GTEST_SKIP() << "Bindless disabled — PCSS raw-depth slots are never registered";

        TextureDesc arrayDesc = DepthTargetDesc();
        arrayDesc.arrayLayers = cfg.NumCascades;
        const TextureHandle tex = f.Device->CreateTexture(arrayDesc);
        ASSERT_TRUE(tex.IsValid());

        feature.AdoptPooledShadowMap(f.View, tex, f.Rs, frame);
        // Populate the memo on the adopting frame.
        ASSERT_NE(feature.EnsurePcssBindlessTextures(f.View, f.Rs, frame), nullptr);

        // Next frame with no re-adopt: the memo is still populated, so only a
        // guard placed ABOVE the cache hit can report absence.
        frame.BeginFrame(1);
        EXPECT_EQ(feature.EnsurePcssBindlessTextures(f.View, f.Rs, frame), nullptr)
            << "the memoised PCSS slots describe a physical that is no longer servable this "
               "frame; the cache hit must not bypass the liveness check";

        f.Device->DestroyTexture(tex);
    }
    f.Down();
}

// Part 2's resource, and the two properties it exists for. Receivers declare
// `sampler2DArrayShadow ge_shadowMapArray` and select a layer by cascade index,
// so the fallback must be (a) a DEPTH array carrying every cascade layer, and
// (b) actually CLEARED — an allocated-but-undefined array is exactly the read
// this fallback replaces, so shape alone buys nothing.
//
// Both are asserted directly. Layer count comes from the device rather than from
// registering a per-layer bindless view: an out-of-range view still yields a
// NON-ZERO bindless index (TextureService::RegisterTextureBindless returns the
// slot and silently substitutes the whole-texture view when CreateTextureView
// fails), so that probe passes on a 1-layer image and cannot fail.
TEST(RenderServicesRGPassTests, CascadeShadowFallbackIsADepthArrayWithEveryCascadeLayer)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        const TextureHandle fallback = f.Rs.GetCascadeShadowFallbackTexture();
        ASSERT_TRUE(fallback.IsValid())
            << "ge_shadowMapArray's fallback must be provisioned alongside its siblings";
        EXPECT_EQ(f.Device->GetTextureFormat(fallback), TextureFormat::D32_FLOAT)
            << "a comparison sampler requires a depth format";
        EXPECT_EQ(f.Device->GetTextureArrayLayers(fallback), kMaxShadowCascades)
            << "receivers index layers 0.." << (kMaxShadowCascades - 1)
            << "; a shorter array is an out-of-range layer read for every cascade above its last";

        // The cleared VALUE, read off EVERY layer. Reading only the last one
        // passes on an array whose middle layers were skipped, and every layer
        // is selected by some cascade index.
        for (uint32_t layer = 0; layer < kMaxShadowCascades; ++layer)
        {
            EXPECT_FLOAT_EQ(ReadDepthFallbackTexel(f, fallback, layer), 0.0f)
                << "layer " << layer
                << " is not at reverse-Z far, so the fallback reads as an occluder (or as "
                   "undefined memory) instead of fully lit";
        }
    }
    f.Down();
}

// The area/spot fallback carries FOUR consumers, and 0.0 is the no-op for all
// four — which is why the value, not just the allocation, is what is asserted:
//   ge_areaShadowMap / ge_spotShadowMap (sampler2DShadow, GreaterOrEqual): the
//     callers clamp Dref into [0,1], so Dref >= 0.0 always passes => fully lit.
//   ge_areaShadowMapRaw (sampler2D, PCSS blocker search): the search counts a
//     blocker where `stored > refDepth`; 0.0 > refDepth is false across [0,1],
//     so it finds none and returns lit.
//   ge_sceneDepth (sampler2D, LinearClamp — NOT a comparison sampler): 0.0 is
//     reverse-Z FAR, which every consumer reads as "no opaque surface in front".
// An unwritten image satisfies none of these except by accident, and freshly
// allocated VRAM often reads as zero — so this assertion is only meaningful
// alongside the mutation check that a non-far clear value fails it.
TEST(RenderServicesRGPassTests, AreaShadowFallbackTexelIsReverseZFar)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        const TextureHandle fallback = f.Rs.GetAreaShadowFallbackTexture();
        ASSERT_TRUE(fallback.IsValid())
            << "ge_areaShadowMap/ge_spotShadowMap/ge_sceneDepth have no texture to bind";
        EXPECT_EQ(f.Device->GetTextureFormat(fallback), TextureFormat::D32_FLOAT)
            << "a comparison sampler requires a depth format";

        EXPECT_FLOAT_EQ(ReadDepthFallbackTexel(f, fallback, 0), 0.0f)
            << "the area/spot fallback is not at reverse-Z far, so it reads as an occluder (or as "
               "undefined memory) on the comparison paths and as a near opaque surface on "
               "ge_sceneDepth";
    }
    f.Down();
}

// ge_pointShadowMap is a sampler2DArrayShadow indexed baseLayer + face, so all
// six face layers are reachable and every one must carry the far value. Layer
// count is asserted from the device: a short array is an out-of-range layer read
// for every face above its last.
TEST(RenderServicesRGPassTests, PointShadowFallbackIsASixLayerArrayAtReverseZFarOnEveryLayer)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        const TextureHandle fallback = f.Rs.GetPointShadowFallbackTexture();
        ASSERT_TRUE(fallback.IsValid()) << "ge_pointShadowMap has no texture to bind";
        EXPECT_EQ(f.Device->GetTextureFormat(fallback), TextureFormat::D32_FLOAT)
            << "a comparison sampler requires a depth format";
        ASSERT_EQ(f.Device->GetTextureArrayLayers(fallback), kPointShadowFaceCount)
            << "receivers index layers 0.." << (kPointShadowFaceCount - 1)
            << "; a shorter array is an out-of-range layer read for the faces above its last";

        for (uint32_t layer = 0; layer < kPointShadowFaceCount; ++layer)
        {
            EXPECT_FLOAT_EQ(ReadDepthFallbackTexel(f, fallback, layer), 0.0f)
                << "face layer " << layer
                << " is not at reverse-Z far, so a point light with no atlas shadows that face "
                   "instead of leaving it lit";
        }
    }
    f.Down();
}

// "A cascade array is missing" is only a producer bug if the producer had
// COMMITTED to importing one. ShadowMapNode::DeclareForView has six early-outs
// above the import (no feature, upload-alloc failure, no view desc / no camera
// id, no camera data, and a zero projection — a thumbnail camera before its
// first update); the feature adds ViewNeedsCascades and the directional-light
// resolve on top. On every one of those the view still has shadow casters and a
// shadow-casting directional, and still renders a world pass.
//
// This reproduces that shape — casters live, a casting directional submitted,
// and no cascade declare — and requires SILENCE. A consumer-side predicate that
// re-derives the decision cannot distinguish it from a real producer bug, and
// the diagnostic is an Error plus assert(false) under GE_DEV_DIAG (live in
// DebugFast), so a false positive aborts here rather than merely logging.
TEST(RenderServicesRGPassTests, NoCascadeDiagnosticWhenTheArmNeverCommittedToImporting)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        // Casters live => ViewNeedsShadowCascadePasses is true.
        auto depHandle = f.Rs.RegisterDepthEmit(
            [&](DepthEmitContext& ctx, DepthPassType passType)
            {
                if (ctx.ViewId == f.View && passType == DepthPassType::ShadowCascade)
                    ctx.Services->EmitDepthCommand(ctx.ViewId, passType, DrawCommand{});
            });
        f.Rs.BeginWorldDrawFrame();

        // A shadow-casting primary directional. Submitted AFTER
        // BeginWorldDrawFrame, which clears the per-frame light lists — submitting
        // before it silently drops the light and makes this test vacuous.
        const auto* viewDesc = f.Rs.Views().FindViewDesc(f.View);
        ASSERT_NE(viewDesc, nullptr);
        ExtractedLight sun{};
        sun.type = GameEngine::Components::LightType::Directional;
        sun.castsShadows = 1;
        f.Rs.SubmitLight(viewDesc->worldId, sun);
        f.Rs.BuildWorldBatchKeys();

        // Verify BOTH halves of the replaced predicate are satisfied, or a green
        // result here would prove nothing about the diagnostic.
        ASSERT_TRUE(f.Rs.ViewNeedsShadowCascadePasses(f.View))
            << "setup: the caster half must be TRUE";
        const ExtractedLight* primary =
            SelectPrimaryDirectional(f.Rs.GetWorldLights(viewDesc->worldId));
        ASSERT_NE(primary, nullptr) << "setup: the directional half must resolve a light";
        ASSERT_NE(primary->castsShadows, 0u) << "setup: that light must cast shadows";

        // Deliberately NO cascade declare: this is the producer bailing at one of
        // its gates. The world pass must bind the fallback without complaining.
        RenderGraph::RGTexture color = frame.ImportPersistentTexture("Owed.Color", ColorTargetDesc());
        RenderGraph::RGTexture depth = frame.ImportPersistentTexture("Owed.Depth", DepthTargetDesc());
        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        const auto world =
            f.Rs.AddWorldPassForView(frame, f.View, targets, MaterialKeyword::Shadows);
        ASSERT_TRUE(world.Pass.IsValid());

        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();

        depHandle.Reset();
    }
    f.Down();
}

// The Shadows keyword is blueprint-driven (WorldRenderNode parses it from the
// pipeline JSON) and never consults ShadowMapRenderFeature, so a Shadows pass can
// be declared in a pipeline that has no ShadowMap node — and then the feature,
// which owns the comparison sampler the world pass used to depend on, does not
// exist. Binding 9 is statically declared by every such receiver, so leaving it
// unwritten is the VUID-08114 family. Both halves of the pair must therefore come
// from somewhere that is always present: RenderServices itself.
TEST(RenderServicesRGPassTests, CascadeShadowTexturePairIsAvailableWithoutTheShadowFeature)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        ASSERT_EQ(f.Rs.GetFeature<ShadowMapRenderFeature>(), nullptr)
            << "setup: this fixture must NOT have the shadow feature, that is the case under test";
        EXPECT_TRUE(f.Rs.GetCascadeShadowFallbackTexture().IsValid())
            << "ge_shadowMapArray has no texture to bind on a Shadows pass with no ShadowMap node";
        EXPECT_TRUE(f.Rs.GetCascadeShadowSampler().IsValid())
            << "ge_shadowMapArray has no comparison sampler to bind: the feature-owned sampler is "
               "the only other source and the feature is absent";
    }
    f.Down();
}

// Adopting a different pooled physical must RELEASE the old physical's PCSS
// bindless registrations, not merely drop the feature's index map.
//
// The registrations own the single-layer VkImageViews the blocker search reads
// through, and TextureService's bindless cache is keyed on the texture's handle
// id. Dropping the index map alone leaves those slots allocated forever (one per
// cascade per realloc) with their descriptors pointing at views of a texture the
// pool is about to free, and leaves the id-keyed entries in place — so the next
// registration for the same id is served from the stale cache instead of being
// re-issued.
//
// Adopting A -> B -> A makes that observable without depending on handle-id
// reuse: A's slots are freed when the feature adopts away from it, so the second
// registration on A must hand back FRESH indices. Under the unfixed code A's
// cache entries survive and the identical indices come back.
TEST(RenderServicesRGPassTests, AdoptingANewPhysicalReleasesTheOldPcssBindlessSlots)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        // The adopt/serve pair is frame-scoped; one live frame is all this probe
        // needs — it is about slot RELEASE, not about staleness.
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 128;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        if (!f.Rs.Textures().IsBindlessEnabled())
            GTEST_SKIP() << "Bindless disabled — PCSS raw-depth slots are never registered";

        TextureDesc arrayDesc = DepthTargetDesc();
        arrayDesc.arrayLayers = cfg.NumCascades;
        const TextureHandle texA = f.Device->CreateTexture(arrayDesc);
        const TextureHandle texB = f.Device->CreateTexture(arrayDesc);
        ASSERT_TRUE(texA.IsValid());
        ASSERT_TRUE(texB.IsValid());

        auto registerOn = [&](TextureHandle tex, uint32_t (&out)[2])
        {
            feature.AdoptPooledShadowMap(f.View, tex, f.Rs, frame);
            const auto* idx = feature.EnsurePcssBindlessTextures(f.View, f.Rs, frame);
            ASSERT_NE(idx, nullptr);
            for (uint32_t c = 0; c < cfg.NumCascades; ++c)
            {
                // 0 is the bindless "not set" sentinel — a real slot is never 0.
                ASSERT_NE(idx->Indices[c], 0u);
                out[c] = idx->Indices[c];
            }
        };

        uint32_t firstOnA[2]{};
        uint32_t onB[2]{};
        uint32_t secondOnA[2]{};
        registerOn(texA, firstOnA);
        registerOn(texB, onB);
        registerOn(texA, secondOnA);

        for (uint32_t c = 0; c < cfg.NumCascades; ++c)
        {
            EXPECT_NE(secondOnA[c], firstOnA[c])
                << "cascade " << c << ": re-registering texA returned its ORIGINAL slot, so "
                   "adopting texB never released texA's bindless registrations";
            // A distinct live texture must never share a slot with another.
            EXPECT_NE(onB[c], firstOnA[c]) << "cascade " << c;
        }

        f.Device->DestroyTexture(texA);
        f.Device->DestroyTexture(texB);
    }
    f.Down();
}

// E1 (A1.1 pre-move lock) — the cascade producer's read-set equivalence: with
// the SkinPaletteAtlas published into the frame, the declared cascade pass must
// Read the IDENTICAL RGBuffer id the spine published (m_FrameRG.SkinPaletteAtlas),
// re-derived through the FeatureDeclareContext snapshot. This is an edge/read-set
// assertion, not a pass-name one: it locks that moving the body from RenderServices
// into ShadowMapRenderFeature preserves the skinning->cascade RAW edge on the
// same id. Written against the CURRENT RS declaration path; re-pointed to the
// feature path when the body moves (S1). (DrawStreamOrdering's positive edge needs
// a live bucketer — unavailable in this minimal harness; its coverage lives in the
// full-pipeline RenderPipelineDeclareTests golden assertion.)
TEST(RenderServicesRGPassTests, CascadeProducerReadSetSurvivesTheFeatureMove)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 256;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        // Live caster (HasShadowCasters via HasDepthCommands) so ViewNeedsCascades.
        auto depHandle = f.Rs.RegisterDepthEmit(
            [&](DepthEmitContext& ctx, DepthPassType passType)
            {
                if (ctx.ViewId == f.View && passType == DepthPassType::ShadowCascade)
                    ctx.Services->EmitDepthCommand(ctx.ViewId, passType, DrawCommand{});
            });

        f.Rs.BeginWorldDrawFrame();
        // Prime the per-frame pools exactly as the render loop does after
        // BeginWorldDrawFrame — this is what allocates the BonePalette buffer the
        // SkinPaletteAtlas publishes (BeginWorldDrawFrame alone does not).
        const uint32_t frameIdx = f.Device->GetFrameIndex();
        f.Rs.GetPerFrameWritePool().BeginFrame(frameIdx);
        f.Rs.GetSkinPaletteAtlas().BeginFrame(f.Rs.GetPerFrameWritePool(), 0);
        f.Rs.BuildWorldBatchKeys();

        CascadeFrameData fd{};
        fd.NumCascades = 2;
        feature.CacheFrameData(f.View, fd);

        // Publish the SkinPaletteAtlas spine value (the atlas pool is live above).
        // This is the id the cascade producer must Read.
        f.Rs.ScheduleGpuSkinningAndRetarget(frame);
        const RenderGraph::RGBuffer atlas = f.Rs.FrameRG().SkinPaletteAtlas;
        ASSERT_TRUE(atlas.IsValid())
            << "SkinPaletteAtlas must be published for the read-set lock to mean anything";

        // The ctx snapshot must carry the IDENTICAL id (snapshot fidelity — the E1
        // failure mode is a stale/foreign/re-derived value). MakeFeatureDeclareContext
        // is the single snapshot site the feature path reads through.
        FeatureDeclareContext ctx = f.Rs.MakeFeatureDeclareContext(
            frame, f.View, cfg.NumCascades, cfg.Resolution, nullptr, {});
        EXPECT_EQ(ctx.SkinPaletteAtlas.Id, atlas.Id)
            << "ctx snapshot must carry the published atlas id, frame-validated";
        EXPECT_TRUE(ctx.ViewNeedsCascades);

        // Declare through the feature path (A1.1 S1) — the body moved out of
        // RenderServices, but the read-set must be unchanged.
        const RenderGraph::RGPass cascade =
            feature.DeclareCascadePass(frame, f.Rs, ctx, 0, "Cascade0");
        ASSERT_TRUE(cascade.IsValid());

        // THE lock: the pass Reads the published atlas id (not a re-derived one,
        // not a dropped edge).
        EXPECT_TRUE(frame.Graph().HasReadAccess(cascade.Id, atlas.Id))
            << "cascade must Read the published SkinPaletteAtlas id (skinning->cascade RAW edge)";

        depHandle.Reset();
    }
    f.Down();
}

// A palette upload past the bone-palette ring's capacity grows the ring in the frame. The frame
// then copies the replaced ring's bytes into the atlas before the world pass reads it.
// A frame without a growth declares no copy.
TEST(RenderServicesRGPassTests, AnInFrameGrowthCopiesThePalettesBeforeTheFirstAtlasReader)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        for (uint32_t frameIndex = 0; frameIndex < 2; ++frameIndex)
        {
            const bool grows = frameIndex == 0;
            RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
            frame.BeginFrame(frameIndex);
            f.Rs.BeginWorldDrawFrame();
            f.Rs.GetPerFrameWritePool().BeginFrame(frameIndex);
            SkinPaletteAtlas& atlas = f.Rs.GetSkinPaletteAtlas();
            atlas.BeginFrame(f.Rs.GetPerFrameWritePool(), 0);
            if (grows)
            {
                const auto boneCount =
                    static_cast<uint32_t>(atlas.GetCapacityBytes() / SkinPaletteAtlas::kBytesPerBone + 1);
                SkinPalette palette;
                palette.Write().assign(static_cast<size_t>(boneCount) * 16u, 0.0f);
                ASSERT_TRUE(atlas.Upload(1u, palette, boneCount).valid);
            }
            f.Rs.BuildWorldBatchKeys();
            f.Rs.ScheduleGpuSkinningAndRetarget(frame);

            const RenderGraph::RGTexture color = frame.ImportPersistentTexture("GrowthCopy.Color", ColorTargetDesc());
            const RenderGraph::RGTexture depth = frame.ImportPersistentTexture("GrowthCopy.Depth", DepthTargetDesc());
            RenderServices::WorldPassTargetsRG targets{};
            targets.Color = color;
            targets.Depth = depth;
            const auto world = f.Rs.AddWorldPassForView(frame, f.View, targets);
            ASSERT_TRUE(world.Pass.IsValid());
            frame.MarkOutput(world.EffectiveColor);
            frame.Execute();
            f.Device->WaitForIdle();

            const RenderGraph::RGGraph& graph = frame.Graph();
            const RenderGraph::RGBuffer atlasBuffer = f.Rs.FrameRG().SkinPaletteAtlas;
            ASSERT_TRUE(graph.HasReadAccess(world.Pass.Id, atlasBuffer.Id)) << "the world pass reads the atlas";
            RenderGraph::RGPassId copy = RenderGraph::kInvalidId;
            for (RenderGraph::RGPassId pass = 0; pass < graph.PassCount(); ++pass)
                if (std::string(graph.PassName(pass)) == "SkinPaletteGrowthCopy")
                    copy = pass;
            if (!grows)
            {
                EXPECT_EQ(copy, RenderGraph::kInvalidId) << "a frame without a growth declares no copy";
                continue;
            }
            ASSERT_NE(copy, RenderGraph::kInvalidId) << "the growth frame declares the copy";
            EXPECT_TRUE(graph.HasWriteAccess(copy, atlasBuffer.Id)) << "the copy declares its atlas write";
            EXPECT_FALSE(graph.IsCulled(copy)) << "the graph keeps the copy";
            EXPECT_LT(ScheduledIndexOf(graph, copy), ScheduledIndexOf(graph, world.Pass.Id))
                << "the copy runs before the world pass reads the atlas";
        }
    }
    f.Down();
}

// The area-shadow arm: declared only
// with a valid area light, scheduled before the world pass, and the world's
// sampled read chains from its depth write (the AreaShadowData upload-alloc
// identity is structural: one ViewFrameRG field written by the arm, read by
// the binding table). Re-pointed to the feature per-family entry after the
// punctual body moved to ShadowMapRenderFeature (A1.1 S2): the "valid area
// light" gate is now the ctx.AreaShadow snapshot MakeFeatureDeclareContext
// resolves, so the decline case builds a ctx before submitting the light.
TEST(RenderServicesRGPassTests, AreaShadowArmDeclaresOnlyWithAValidAreaLight)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 256;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        // A caster (HasShadowCasters) — same synthetic emit as T5.
        auto depHandle = f.Rs.RegisterDepthEmit(
            [&](DepthEmitContext& ctx, DepthPassType passType)
            {
                if (ctx.ViewId == f.View && passType == DepthPassType::ShadowCascade)
                    ctx.Services->EmitDepthCommand(ctx.ViewId, passType, DrawCommand{});
            });

        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();

        // No valid area light yet: the ctx snapshot carries no AreaShadow, so the
        // feature arm declines at declaration.
        {
            const FeatureDeclareContext noLight =
                f.Rs.MakeFeatureDeclareContext(frame, f.View, cfg.NumCascades, 128, nullptr, {});
            EXPECT_FALSE(feature.DeclareAreaPass(frame, f.Rs, noLight).IsValid());
        }

        ExtractedLight area{};
        area.type = GameEngine::Components::LightType::Area;
        area.castsLight = 1;
        area.castsShadows = 1;
        area.directionWS[1] = -1.0f;
        area.upWS[2] = 1.0f;
        area.rightWS[0] = 1.0f;
        area.areaWidth = 1.0f;
        area.areaHeight = 1.0f;
        area.range = 10.0f;
        area.intensity = 1.0f;
        f.Rs.SubmitLight(/*worldId=*/0u, area);

        // Now the ctx resolves a valid AreaShadow => the arm declares.
        const FeatureDeclareContext ctx =
            f.Rs.MakeFeatureDeclareContext(frame, f.View, cfg.NumCascades, 128, nullptr, {});
        const RenderGraph::RGPass areaPass = feature.DeclareAreaPass(frame, f.Rs, ctx);
        ASSERT_TRUE(areaPass.IsValid());

        RenderGraph::RGTexture color = frame.ImportPersistentTexture("F9.Color", ColorTargetDesc());
        RenderGraph::RGTexture depth = frame.ImportPersistentTexture("F9.Depth", DepthTargetDesc());
        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        const auto world =
            f.Rs.AddWorldPassForView(frame, f.View, targets, MaterialKeyword::Shadows);
        ASSERT_TRUE(world.Pass.IsValid());

        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();

        // The area pass attaches the pool-imported map; the world's sampled
        // read chains from its depth write on the SAME resource id.
        const RenderGraph::RGAttachmentRec* areaRec = nullptr;
        for (const auto& rec : frame.Attachments())
            if (rec.Pass == areaPass.Id && rec.IsDepth)
                areaRec = &rec;
        ASSERT_NE(areaRec, nullptr);
        EXPECT_LT(ScheduledIndexOf(frame.Graph(), areaPass.Id),
                  ScheduledIndexOf(frame.Graph(), world.Pass.Id));
        bool sawRaw = false;
        for (const RenderGraph::RGBarrier& b : frame.Graph().Barriers())
            if (b.Resource == areaRec->Tex && (b.SrcAccess & RenderGraph::RGAccessMask::DepthWrite) != 0 &&
                (b.DstAccess & RenderGraph::RGAccessMask::ShaderRead) != 0)
                sawRaw = true;
        EXPECT_TRUE(sawRaw) << "world's area-map sample must chain from the area depth write";

        depHandle.Reset();
    }
    f.Down();
}

// T6 — the wrong-order contract: buckets registered but the bucketer never
// declared into this frame => the world pass is still declared, but NO
// DrawStreamOrdering read exists (a stale/foreign value must never be read;
// the arm logs the misuse loudly).
TEST(RenderServicesRGPassTests, WorldWithoutBucketerDeclaresNoOrderingRead)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        RenderGraph::RGTexture color = frame.ImportPersistentTexture("RGT6.Color", ColorTargetDesc());
        RenderGraph::RGTexture depth = frame.ImportPersistentTexture("RGT6.Depth", DepthTargetDesc());

        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();

        // Slices registered directly (the scatter's CPU staging) — but
        // ScheduleWorldBucketerDispatches(frame) is deliberately NOT called.
        auto* builder = f.Rs.GetDrawStreamBuilder();
        ASSERT_NE(builder, nullptr);
        builder->BeginArenaFrame();
        Rendering::GPUDrawStreamBuilder::SliceRegistration slice{};
        slice.viewId = 1u;
        builder->RegisterSlice(slice);
        ASSERT_NE(builder->GetPendingSliceCount(), 0u);

        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        const auto world = f.Rs.AddWorldPassForView(frame, f.View, targets);
        ASSERT_TRUE(world.Pass.IsValid()) << "misuse is diagnosed, not fatal";
        EXPECT_FALSE(f.Rs.FrameRG().DrawStreamOrdering.IsValid())
            << "no bucketer declaration into this frame => no ordering value published";

        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();
    }
    f.Down();
}

// T7 — the consume-only shadow gate: a Shadows-keyword world pass with NO
// cascade producer this frame must not CREATE the pooled array (a
// Resolution²×cascades D32 allocation for an array nothing ever writes —
// the shadowless-pipeline-with-shadow-capable-materials shape). The world
// binds the dummy exactly like a keyword-less view. The CSM feature is
// initialized so the old behavior (world-creates) WOULD have allocated.
TEST(RenderServicesRGPassTests, ShadowsKeywordWithoutAProducerAllocatesNoArray)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        auto& feature = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 256;
        ASSERT_TRUE(feature.Initialize(f.Device.get(), cfg));

        RenderGraph::RGTexture color = frame.ImportPersistentTexture("RGT7.Color", ColorTargetDesc());
        RenderGraph::RGTexture depth = frame.ImportPersistentTexture("RGT7.Depth", DepthTargetDesc());

        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();

        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        const auto world =
            f.Rs.AddWorldPassForView(frame, f.View, targets, MaterialKeyword::Shadows);
        ASSERT_TRUE(world.Pass.IsValid());

        EXPECT_EQ(pools.Persistent.Size(), 2u)
            << "no producer arm ran this frame — the world must not create the shadow array";

        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();
    }
    f.Down();
}

// View-participation contract that the editor scene view leans on. Every
// per-view consumer — ScheduleViewCullingDispatches, the shadow dispatches,
// extraction, the world pass — skips a view whose ActiveRenderLayerMask() is 0.
// An OnDemand view carries that mask only while its owner re-arms it each frame
// via RequestViewFrame; a scene-view controller whose pane stops declaring
// (quad view toggled off, a collapsed/hidden pane, an inactive split) simply
// stops re-arming, so the view lapses out of GPU culling within two frames
// without a ReleaseView — its viewId, and thus its HZB visibility history,
// survive so re-declaring revives it. Regression guard against the orphaned
// scene-view culling dispatches that used to run forever.
TEST(RenderServicesRGPassTests, OnDemandViewLapsesOutOfCullingWhenNotReArmed)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        const CameraId camId = f.Rs.Views().AllocateCamera("OnDemandTestCam");
        const ViewId onDemand = f.Rs.Views().AllocateView("OnDemandTestView", camId,
                                                  ViewPurpose::EditorScene,
                                                  ViewParticipation::OnDemand);
        f.Rs.Views().SetViewRenderLayerMask(onDemand, GameEngine::Rendering::RenderLayerMask::Default());

        const auto mask = [&](ViewId id) -> uint32_t
        {
            const ViewDesc* v = f.Rs.Views().FindViewDesc(id);
            return v ? v->ActiveRenderLayerMask().Bits : 0u;
        };

        // f.View is an Always view (fixture default); the fresh OnDemand view is
        // dormant until armed.
        EXPECT_EQ(mask(onDemand), 0u) << "unarmed OnDemand view must not be culled";
        EXPECT_NE(mask(f.View), 0u) << "Always view participates unconditionally";

        // Arm for the frame: participates now and through the next BeginWorldDrawFrame
        // (RequestViewFrame primes participationFrames = 2).
        f.Rs.Views().RequestViewFrame(onDemand);
        EXPECT_NE(mask(onDemand), 0u) << "armed OnDemand view participates";

        f.Rs.BeginWorldDrawFrame(); // 2 -> 1
        EXPECT_NE(mask(onDemand), 0u) << "armed view still feeds the frame it was requested for";

        f.Rs.BeginWorldDrawFrame(); // 1 -> 0
        EXPECT_EQ(mask(onDemand), 0u)
            << "an OnDemand view that is not re-armed lapses out of per-view GPU work";
        EXPECT_NE(mask(f.View), 0u) << "the Always view keeps participating regardless of frames";

        // Re-arming revives the same view — no realloc, HZB history (keyed by viewId) intact.
        f.Rs.Views().RequestViewFrame(onDemand);
        EXPECT_NE(mask(onDemand), 0u) << "re-arming a lapsed OnDemand view revives it";
    }
    f.Down();
}

// The world scatter registers slices only for views that participate this frame.
// A view with no active layer (the "Game View" CameraSystem allocates before a
// render setup binds its targets, an idle thumbnail lane) declares no pass that
// reads a slice, so it must not cost a scatter dispatch either: without the gate
// its slice skipped visibility and wrote a record for every instance of its world.
TEST(RenderServicesRGPassTests, WorldScatterRegistersSlicesOnlyForParticipatingViews)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        auto* builder = f.Rs.GetDrawStreamBuilder();
        ASSERT_NE(builder, nullptr);
        if (!builder->GetOrCreateScatterPipeline().IsValid())
            GTEST_SKIP() << "draw_command_scatter.shaderpkg unavailable";

        Rendering::GPUInstance instance{};
        f.Rs.GetGPUScene()->AddInstance(instance);

        const ViewId dormant = f.Rs.Views().AllocateView(
            "DormantTestView", f.Rs.Views().FindViewDesc(f.View)->cameraId);
        f.Rs.Views().SetViewRenderLayerMask(dormant, GameEngine::Rendering::RenderLayerMask::None());

        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        f.Rs.ScheduleGpuSkinningAndRetarget(frame);
        f.Rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        f.Rs.ScheduleWorldBucketerDispatches(frame);

        using Phase = GPUDrawStreamBuilder::SlicePhase;
        EXPECT_TRUE(builder->HasPublishedRangesForPhase(
            static_cast<uint32_t>(f.View), GPUDrawStreamBuilder::kCascadeIndexNone, Phase::A))
            << "the participating view gets its slice";
        EXPECT_FALSE(builder->HasPublishedRangesForPhase(
            static_cast<uint32_t>(dormant), GPUDrawStreamBuilder::kCascadeIndexNone, Phase::A))
            << "a view with no active layer gets no slice";

        frame.Execute();
        f.Device->WaitForIdle();
    }
    f.Down();
}

// An armed OnDemand view whose owner detached its camera (the bookmark preview after its freeze,
// on the last frame of its arm) has no frustum. The culling loop skips it, so the world scatter
// gives it no slice and builds no point shadow assignment for it, also with a shadow caster submitted.
TEST(RenderServicesRGPassTests, WorldScatterRegistersNoSliceForAViewWithoutACamera)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        auto* builder = f.Rs.GetDrawStreamBuilder();
        ASSERT_NE(builder, nullptr);
        if (!builder->GetOrCreateScatterPipeline().IsValid())
            GTEST_SKIP() << "draw_command_scatter.shaderpkg unavailable";

        Rendering::GPUInstance instance{};
        f.Rs.GetGPUScene()->AddInstance(instance);

        const CameraId camId = f.Rs.Views().AllocateCamera("DetachedTestCam");
        const ViewId detached = f.Rs.Views().AllocateView("DetachedTestView", camId,
                                                          ViewPurpose::EditorPreview,
                                                          ViewParticipation::OnDemand);
        f.Rs.Views().SetViewRenderLayerMask(detached, GameEngine::Rendering::RenderLayerMask::Default());
        f.Rs.Views().RequestViewFrame(detached);
        f.Rs.Views().SetViewCamera(detached, 0);

        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);
        f.Rs.BeginWorldDrawFrame();
        ASSERT_NE(f.Rs.Views().FindViewDesc(detached)->ActiveRenderLayerMask().Bits, 0u)
            << "the view is still armed on this frame";

        WorldSubmissionRecord caster{};
        caster.viewId = detached;
        caster.flags = kSubmissionFlagCastShadows;
        f.Rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&caster, 1u));
        f.Rs.BuildWorldBatchKeys();
        f.Rs.ScheduleGpuSkinningAndRetarget(frame);
        f.Rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        f.Rs.ScheduleWorldBucketerDispatches(frame);

        using Phase = GPUDrawStreamBuilder::SlicePhase;
        EXPECT_TRUE(builder->HasPublishedRangesForPhase(
            static_cast<uint32_t>(f.View), GPUDrawStreamBuilder::kCascadeIndexNone, Phase::A))
            << "the view with a camera gets its slice";
        EXPECT_FALSE(builder->HasPublishedRangesForPhase(
            static_cast<uint32_t>(detached), GPUDrawStreamBuilder::kCascadeIndexNone, Phase::A))
            << "a view without a camera gets no slice";

        frame.Execute();
        f.Device->WaitForIdle();
    }
    f.Down();
}

namespace
{
// One drawable mesh row and one instance of it in `worldId`.
uint32_t AddWorldInstance(GPUScene& scene, uint32_t meshIndex, uint64_t worldId)
{
    Rendering::GPUInstance instance{};
    instance.meshIndex      = meshIndex;
    instance.boundingRadius = 1.0f;
    instance.flags          = Rendering::PackWorldKey16(worldId) << 16u;
    return scene.AddInstance(instance);
}

uint32_t AddTriangleMesh(GPUScene& scene)
{
    Rendering::GPUMesh mesh{};
    mesh.indexCount       = 3u;
    mesh.vertexCount      = 3u;
    mesh.lodCount         = 1u;
    mesh.boundingRadius   = 1.0f;
    mesh.lodIndexCount[0] = 3u;
    return scene.AddMesh(mesh);
}

// A view whose owner scatters it itself, the way a thumbnail or a reflection capture does.
ViewId AllocateOwnScatterView(RsFixture& f, uint64_t worldId)
{
    const ViewId view =
        f.Rs.Views().AllocateView("OwnScatterTestView", f.Rs.Views().FindViewDesc(f.View)->cameraId);
    f.Rs.Views().SetViewWorldId(view, worldId);
    f.Rs.Views().SetViewCullingStrategy(view, std::make_shared<Rendering::NoneCullingStrategy>());
    f.Rs.Views().SetViewSchedulesOwnScatter(view);
    return view;
}
} // namespace

// The owner's own call is the only color slice a view that scatters itself draws from, so the world
// scatter gives it no color slice and no rendered history, but keeps its cascade slice for its shadow
// casters. A view without the property keeps its color slice and its history.
TEST(RenderServicesRGPassTests, AViewThatSchedulesItsOwnScatterGetsNoWorldScatterSlice)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        auto* builder = f.Rs.GetDrawStreamBuilder();
        ASSERT_NE(builder, nullptr);
        if (!builder->GetOrCreateScatterPipeline().IsValid())
            GTEST_SKIP() << "draw_command_scatter.shaderpkg unavailable";

        Rendering::GPUInstance instance{};
        f.Rs.GetGPUScene()->AddInstance(instance);
        const ViewId own = AllocateOwnScatterView(f, 0u);

        // A perspective camera, a shadow-casting sun and a synthetic caster give the view a cascade fit.
        const Mathematics::Vector3 eye{0.0f, 10.0f, -40.0f};
        CameraData camera{};
        camera.view = Mathematics::MakeLookAtLH(eye, Mathematics::Vector3{0.0f, 0.0f, 0.0f},
                                                Mathematics::Vector3{0.0f, 1.0f, 0.0f});
        camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(0.9f, 16.0f / 9.0f, 0.5f, 400.0f);
        camera.viewProj = camera.proj * camera.view;
        camera.cameraPos.x = eye.x;
        camera.cameraPos.y = eye.y;
        camera.cameraPos.z = eye.z;
        camera = ::GameEngine::Tests::TestCameraWithEye(camera);
        const CameraId shadowCamera = f.Rs.Views().AllocateCamera("OwnScatterShadowCam");
        f.Rs.Views().SetCameraData(shadowCamera, camera, {0.5f, 400.0f});
        f.Rs.Views().SetViewCamera(own, shadowCamera);

        auto& shadows = f.Rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = 2;
        cfg.Resolution = 256;
        ASSERT_TRUE(shadows.Initialize(f.Device.get(), cfg));
        auto caster = f.Rs.RegisterDepthEmit(
            [own](DepthEmitContext& ctx, DepthPassType passType)
            {
                if (ctx.ViewId == own && passType == DepthPassType::ShadowCascade)
                    ctx.Services->EmitDepthCommand(ctx.ViewId, passType, DrawCommand{});
            });

        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);
        f.Rs.BeginWorldDrawFrame();
        ExtractedLight sun{};
        sun.type = GameEngine::Components::LightType::Directional;
        sun.castsShadows = 1;
        sun.castsLight = 1;
        sun.directionWS[0] = 0.48f;
        sun.directionWS[1] = -0.6f;
        sun.directionWS[2] = 0.64f;
        f.Rs.SubmitLight(0u, sun);
        f.Rs.BuildWorldBatchKeys();
        // The fit the ShadowMap node authors; the caster cull of this frame refits from it.
        ASSERT_GT(shadows.FitViewCascades(f.Rs, own, 0u, camera, sun,
                                          ShadowMapRenderFeature::DirectionalShadowSettings{})
                      .NumCascades,
                  0u);
        f.Rs.ScheduleGpuSkinningAndRetarget(frame);
        f.Rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        f.Rs.ScheduleWorldBucketerDispatches(frame);

        using Phase = GPUDrawStreamBuilder::SlicePhase;
        EXPECT_FALSE(builder->HasPublishedRangesForPhase(
            static_cast<uint32_t>(own), GPUDrawStreamBuilder::kCascadeIndexNone, Phase::A))
            << "the world scatter must leave the color slice to the view's owner";
        EXPECT_TRUE(builder->HasPublishedRangesForPhase(static_cast<uint32_t>(own), 0u, Phase::A))
            << "the world scatter keeps the shadow slice of a view that scatters its own color";
        EXPECT_FALSE(builder->GetRenderedHistoryForRead(static_cast<uint32_t>(own)).IsValid())
            << "no slice of the world scatter asks for the history of a view that scatters itself";
        EXPECT_TRUE(builder->HasPublishedRangesForPhase(
            static_cast<uint32_t>(f.View), GPUDrawStreamBuilder::kCascadeIndexNone, Phase::A))
            << "a view without the property keeps its slice";
        EXPECT_TRUE(builder->GetRenderedHistoryForRead(static_cast<uint32_t>(f.View)).IsValid())
            << "a view without the property keeps its history";

        frame.Execute();
        f.Device->WaitForIdle();
        caster.Reset();
    }
    f.Down();
}

// An owner changes a row of its own world after the world scatter took its table, and the frame
// flushes the change. No slice of the world scatter reads that row: it has no slice for the view.
TEST(RenderServicesRGPassTests, AnOwnersWorldChangeAfterTheWorldScatterMissesNoRow)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        auto* builder = f.Rs.GetDrawStreamBuilder();
        ASSERT_NE(builder, nullptr);
        if (!builder->GetOrCreateScatterPipeline().IsValid())
            GTEST_SKIP() << "draw_command_scatter.shaderpkg unavailable";

        constexpr uint64_t kMainWorld  = 3u;
        constexpr uint64_t kOwnerWorld = 9u;
        GPUScene& scene = *f.Rs.GetGPUScene();
        const uint32_t mesh = AddTriangleMesh(scene);
        AddWorldInstance(scene, mesh, kMainWorld);
        const uint32_t ownerRow = AddWorldInstance(scene, mesh, kOwnerWorld);
        f.Rs.Views().SetViewWorldId(f.View, kMainWorld);
        AllocateOwnScatterView(f, kOwnerWorld);

        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        f.Rs.ScheduleGpuSkinningAndRetarget(frame);
        f.Rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        f.Rs.ScheduleWorldBucketerDispatches(frame);

        // The owner swaps its model's material: a (material, mesh) key no table of the world
        // scatter has. The instance buffer holds one content per frame, the last flush's.
        Rendering::GPUInstance changed = scene.GetInstances()[ownerRow];
        changed.materialIndex = 5u;
        scene.UpdateInstance(ownerRow, changed);
        scene.FlushGPUBuffers();

        frame.Execute();
        f.Rs.Spine().OnFrameSubmittedRG(frame, frame.SubmissionToken());
        f.Device->WaitForIdle();
        builder->BeginArenaFrame(); // reduces the frame that just completed
        ASSERT_FALSE(builder->GetShadowArcStats().empty()) << "no reading: the check below proves nothing";
        EXPECT_EQ(builder->ReadScatterStats().tableMisses, 0u)
            << "a slice of the world scatter read the owner's changed row against its older table";
    }
    f.Down();
}

// The spine hands each submission to GPU culling too: the occlusion statistics slot that phase B
// opened takes the frame's token, so the reading arrives once the frame completes.
TEST(RenderServicesRGPassTests, TheSpineStampsTheOcclusionStatsSlotOfItsFrame)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        GPUCullingPipeline* culling = f.Rs.GetGPUCullingPipeline();
        ASSERT_NE(culling, nullptr);
        constexpr uint64_t kWorld = 3u;
        GPUScene& scene = *f.Rs.GetGPUScene();
        AddWorldInstance(scene, AddTriangleMesh(scene), kWorld);
        f.Rs.Views().SetViewWorldId(f.View, kWorld);
        f.Rs.Views().SetViewCullingStrategy(f.View, std::make_shared<HzbCullingStrategy>());
        TextureDesc hzbDesc = ColorTargetDesc();
        hzbDesc.width = hzbDesc.height = 1u;
        hzbDesc.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
        hzbDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
        const TextureHandle hzbTex = f.Device->CreateTexture(hzbDesc);
        ASSERT_TRUE(hzbTex.IsValid());
        EXPECT_FALSE(culling->ReadOcclusionStats().valid) << "the first read starts the copies";

        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        f.Rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        const RenderGraph::RGTexture hzb = frame.ImportExternalTexture(
            "Test.HZB", hzbTex, ResourceState::Common, TextureFormat::R32_FLOAT, 1u, 1u);
        culling->ScheduleOcclusionCullPass(frame, &scene, f.View, hzb, /*hzbMipCount=*/1u);

        frame.Execute();
        f.Rs.Spine().OnFrameSubmittedRG(frame, frame.SubmissionToken());
        f.Device->WaitForIdle();
        EXPECT_TRUE(culling->ReadOcclusionStats().valid)
            << "the frame completed, so its occlusion statistics slot must be readable";
        f.Device->DestroyTexture(hzbTex);
    }
    f.Down();
}

// The deforming-motion producer reads per-instance validity from the view's
// rendered level and phase history, so every camera view keeps it without a
// switch: a TAA or reflections view with wind in it gets exact motion by
// default.
TEST(RenderServicesRGPassTests, ACameraViewKeepsTheRenderedHistoryTheMotionProducerReads)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        auto* builder = f.Rs.GetDrawStreamBuilder();
        ASSERT_NE(builder, nullptr);
        if (!builder->GetOrCreateScatterPipeline().IsValid())
            GTEST_SKIP() << "draw_command_scatter.shaderpkg unavailable";

        Rendering::GPUInstance instance{};
        f.Rs.GetGPUScene()->AddInstance(instance);

        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        f.Rs.ScheduleGpuSkinningAndRetarget(frame);
        f.Rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        f.Rs.ScheduleWorldBucketerDispatches(frame);

        EXPECT_TRUE(builder->GetRenderedHistoryForRead(static_cast<uint32_t>(f.View)).IsValid())
            << "the camera slice asks for the history the producer reads validity from";

        frame.Execute();
        f.Device->WaitForIdle();
    }
    f.Down();
}

// A released view frees its rendered history: view ids are never reused, so a
// pair kept past the release would stay allocated until the device goes away.
TEST(RenderServicesRGPassTests, AReleasedViewDropsItsRenderedHistory)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        auto* builder = f.Rs.GetDrawStreamBuilder();
        ASSERT_NE(builder, nullptr);
        if (!builder->GetOrCreateScatterPipeline().IsValid())
            GTEST_SKIP() << "draw_command_scatter.shaderpkg unavailable";

        Rendering::GPUInstance instance{};
        f.Rs.GetGPUScene()->AddInstance(instance);

        const uint32_t viewId = static_cast<uint32_t>(f.View);
        FramePools pools(f.Device.get());
        for (uint64_t frameIndex = 0; frameIndex < 2; ++frameIndex)
        {
            if (frameIndex == 1)
            {
                ASSERT_TRUE(f.Rs.Views().ReleaseView(f.View));
            }
            RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
            frame.BeginFrame(frameIndex);
            f.Rs.BeginWorldDrawFrame();
            f.Rs.BuildWorldBatchKeys();
            f.Rs.ScheduleGpuSkinningAndRetarget(frame);
            f.Rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
            f.Rs.ScheduleWorldBucketerDispatches(frame);

            EXPECT_EQ(builder->GetRenderedHistoryForRead(viewId).IsValid(), frameIndex == 0)
                << "frame " << frameIndex << ": the history lives exactly as long as the view";

            frame.Execute();
            f.Device->WaitForIdle();
        }
    }
    f.Down();
}

// A released view frees its temporal history: a view that reuses the id finds no previous frame.
TEST(RenderServicesRGPassTests, AReleasedViewDropsItsTemporalHistory)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        ViewTemporalHistory& history = f.Rs.TemporalHistory();
        const ViewTemporalSample sample{};
        bool previousValid = false;
        // A frame's submitted count moves past the previous frame once that frame reached submission.
        history.Advance(f.View, 1u, sample, 0u);
        history.Advance(f.View, 2u, sample, 1u, &previousValid);
        ASSERT_TRUE(previousValid) << "the live view pairs with its previous frame";

        ASSERT_TRUE(f.Rs.Views().ReleaseView(f.View));
        history.Advance(f.View, 3u, sample, 2u, &previousValid);
        EXPECT_FALSE(previousValid) << "the release dropped the view's history";
    }
    f.Down();
}

// The per-slice answer is this frame's, not the first frame's: the slice flags
// are reset with the range map, so a view that stops participating stops
// reporting ranges on the next frame.
TEST(RenderServicesRGPassTests, PublishedRangesForAPhaseAreThisFramesOnly)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        auto* builder = f.Rs.GetDrawStreamBuilder();
        ASSERT_NE(builder, nullptr);
        if (!builder->GetOrCreateScatterPipeline().IsValid())
            GTEST_SKIP() << "draw_command_scatter.shaderpkg unavailable";

        Rendering::GPUInstance instance{};
        f.Rs.GetGPUScene()->AddInstance(instance);

        using Phase = GPUDrawStreamBuilder::SlicePhase;
        const uint32_t viewId = static_cast<uint32_t>(f.View);
        FramePools pools(f.Device.get());
        for (uint64_t frameIndex = 0; frameIndex < 2; ++frameIndex)
        {
            // The second frame puts the view to sleep: it registers no slice.
            if (frameIndex == 1)
                f.Rs.Views().SetViewRenderLayerMask(f.View, GameEngine::Rendering::RenderLayerMask::None());
            RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
            frame.BeginFrame(frameIndex);
            f.Rs.BeginWorldDrawFrame();
            f.Rs.BuildWorldBatchKeys();
            f.Rs.ScheduleGpuSkinningAndRetarget(frame);
            f.Rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
            f.Rs.ScheduleWorldBucketerDispatches(frame);

            EXPECT_EQ(builder->HasPublishedRangesForPhase(viewId, GPUDrawStreamBuilder::kCascadeIndexNone,
                                                          Phase::A),
                      frameIndex == 0)
                << "frame " << frameIndex;
            EXPECT_FALSE(builder->HasPublishedRangesForPhase(
                viewId, GPUDrawStreamBuilder::kCascadeIndexNone, Phase::B))
                << "no phase-B slice was registered on frame " << frameIndex;

            frame.Execute();
            f.Device->WaitForIdle();
        }
    }
    f.Down();
}

// L6 — the forward-sampled buffer read stamp. EmitForwardSampledBufferRead
// stamps each entry with the frame it was imported into (pointer, frameIndex);
// the world pass declares an entry only while that stamp matches, so a
// re-begun incarnation (same pointer, new index) or a foreign frame pointer
// must not validate it.
namespace
{
bool HasForwardSampledBufferReadFor(const RenderServices& rs, ViewId viewId,
                                    RenderGraph::RGFrame& frame, RenderGraph::RGBuffer buffer)
{
    const auto* pv = rs.Views().FindPerView(viewId);
    if (!pv)
        return false;
    for (const auto& read : pv->ForwardSampledBufferRG)
    {
        if (read.Buffer.Id == buffer.Id && read.For.IsFor(frame))
            return true;
    }
    return false;
}
} // namespace

TEST(RenderServicesRGPassTests, ForwardSampledBufferReadGoesStaleOnReBeginAndForeignFrame)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        BufferDesc bd{};
        bd.size = 64;
        bd.usage = static_cast<uint32_t>(BufferUsage::Indirect);
        const RenderGraph::RGBuffer args = frame.CreateBuffer("ForwardArgs.Probe", bd);
        ASSERT_TRUE(args.IsValid());

        f.Rs.EmitForwardSampledBufferRead(frame, f.View, args, RenderGraph::RGBufferRead::Indirect,
                                           ForwardBufferReaders::WorldPass);
        EXPECT_TRUE(HasForwardSampledBufferReadFor(f.Rs, f.View, frame, args))
            << "the importing frame sees the emitted read";

        // Re-begin the SAME frame pointer at a new index: the stamped entry is a
        // stale incarnation, so the world pass must not declare it.
        frame.BeginFrame(1);
        EXPECT_FALSE(HasForwardSampledBufferReadFor(f.Rs, f.View, frame, args))
            << "a re-begun incarnation must not validate the prior frame's ids";

        // A foreign frame pointer never matches either.
        RenderGraph::RGFrame foreign(f.Device.get(), &pools.Persistent, &pools.Transient,
                                     &pools.Ring);
        foreign.BeginFrame(0);
        EXPECT_FALSE(HasForwardSampledBufferReadFor(f.Rs, f.View, foreign, args))
            << "a foreign frame must not validate the emitted read";
    }
    f.Down();
}

// A forward producer's prepass head rides with its colour draw (#2433). EmitForwardCommand puts the head into
// the view's camera-prepass stream with the draw, and emitting the view's forward draws again (a frame or a
// capture that runs the producers a second time) replaces the heads with the draws, so the prepass never
// draws a head twice or the head of a draw that is no longer emitted. Re-running the light-space depth
// producers (ShadowMapNode, once the cascades are cached) leaves the heads alone.
TEST(RenderServicesRGPassTests, AForwardDrawsPrepassHeadIsReplacedWithItWhenTheViewIsEmittedAgain)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        constexpr uint32_t kHeadMarker = 7u;
        uint32_t emits = 0;
        const auto producer = f.Rs.RegisterForwardEmit(
            [&](ForwardEmitContext& ctx)
            {
                if (ctx.ViewId != f.View)
                    return;
                ++emits;
                DrawCommand colour{};
                colour.IndexCount = 3;
                DrawCommand head = colour;
                head.FirstIndex = kHeadMarker;
                f.Rs.EmitForwardCommand(ctx.ViewId, colour, ForwardDrawDepth::Prepass, &head);
            });

        f.Rs.EmitProducerForwardCommandsForView(f.View);
        ASSERT_EQ(emits, 1u);
        ASSERT_EQ(f.Rs.GetForwardCommands(f.View).size(), 1u);
        const auto heads = f.Rs.GetDepthCommands(f.View, DepthPassType::Prepass);
        ASSERT_EQ(heads.size(), 1u) << "the draw's head goes into the prepass stream with the draw";
        EXPECT_EQ(heads[0].FirstIndex, kHeadMarker);

        f.Rs.EmitProducerForwardCommandsForView(f.View);
        ASSERT_EQ(emits, 2u);
        EXPECT_EQ(f.Rs.GetForwardCommands(f.View).size(), 1u);
        EXPECT_EQ(f.Rs.GetDepthCommands(f.View, DepthPassType::Prepass).size(), 1u)
            << "emitting the view again replaces its prepass heads with its draws";

        f.Rs.EmitProducerDepthCommandsForView(f.View);
        EXPECT_EQ(f.Rs.GetDepthCommands(f.View, DepthPassType::Prepass).size(), 1u)
            << "re-running the light-space depth producers leaves the camera prepass's heads alone";
    }
    f.Down();
}

// The camera prepass declares a read of every buffer the heads of its view's forward draws read
// (ForwardBufferReaders::WorldPassAndPrepass): the compute that writes the buffer this frame (CBT.Update, the
// grass placement) is then scheduled ahead of the prepass and the prepass draws this frame's geometry, not
// last frame's. A buffer only the world pass's draws read (ForwardBufferReaders::WorldPass) is not read by
// the prepass.
TEST(RenderServicesRGPassTests, ThePrepassReadsTheBuffersItsHeadsReadAfterTheirWriter)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        BufferDesc bd{};
        bd.size = 64;
        bd.usage = static_cast<uint32_t>(BufferUsage::Indirect) | static_cast<uint32_t>(BufferUsage::Storage);
        const RenderGraph::RGBuffer headArgs = frame.CreateBuffer("HeadArgs.Probe", bd);
        const RenderGraph::RGBuffer worldArgs = frame.CreateBuffer("WorldArgs.Probe", bd);
        const RenderGraph::RGPass writer = frame.AddComputePass(
            "HeadArgs.Write", Rendering::PassPhase::kEarlySetup,
            [&](RenderGraph::RGPassBuilder& p)
            {
                p.Write(headArgs, RenderGraph::RGBufferWrite::Storage);
                p.Write(worldArgs, RenderGraph::RGBufferWrite::Storage);
            },
            [](RenderGraph::RGContext&) {});
        const RenderGraph::RGTexture color = frame.ImportPersistentTexture("HeadReads.Color", ColorTargetDesc());
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture("HeadReads.Depth", DepthTargetDesc());

        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        f.Rs.EmitForwardSampledBufferRead(frame, f.View, headArgs, RenderGraph::RGBufferRead::Indirect,
                                          ForwardBufferReaders::WorldPassAndPrepass);
        f.Rs.EmitForwardSampledBufferRead(frame, f.View, worldArgs, RenderGraph::RGBufferRead::Indirect,
                                          ForwardBufferReaders::WorldPass);
        f.Rs.ScheduleGpuSkinningAndRetarget(frame);
        f.Rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        f.Rs.ScheduleWorldBucketerDispatches(frame);
        const RenderGraph::RGPass prepass = f.Rs.AddWorldDepthPrepassForView(frame, f.View, depth, 0.0f);
        ASSERT_TRUE(prepass.IsValid());
        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        const auto world = f.Rs.AddWorldPassForView(frame, f.View, targets);
        ASSERT_TRUE(world.Pass.IsValid());
        frame.MarkOutput(world.EffectiveColor);
        frame.Execute();
        f.Device->WaitForIdle();

        bool prepassReadsHeadArgs = false;
        bool prepassReadsWorldArgs = false;
        bool worldReadsWorldArgs = false;
        for (const RenderGraph::RGAccessRecord& access : frame.Graph().Accesses())
        {
            prepassReadsHeadArgs |= access.Pass == prepass.Id && access.Resource == headArgs.Id;
            prepassReadsWorldArgs |= access.Pass == prepass.Id && access.Resource == worldArgs.Id;
            worldReadsWorldArgs |= access.Pass == world.Pass.Id && access.Resource == worldArgs.Id;
        }
        EXPECT_TRUE(prepassReadsHeadArgs) << "the prepass declares the read its heads need";
        EXPECT_FALSE(prepassReadsWorldArgs) << "a buffer only the world pass's draws read stays out of the prepass";
        EXPECT_TRUE(worldReadsWorldArgs);
        EXPECT_LT(ScheduledIndexOf(frame.Graph(), writer.Id), ScheduledIndexOf(frame.Graph(), prepass.Id))
            << "the buffer's writer runs before the prepass that draws from it";
    }
    f.Down();
}

// A ring slot is packed only when the material content epoch, the material count, a default texture index, the owner of
// a row or the ring placement changed since it was last packed. On an idle scene the pack count climbs once for each
// ring slot and then stays. A property edit or an unregistered material advances it by one ring cycle.
TEST(RenderServicesRGPassTests, MaterialParamsPackSkipGate)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    if (!f.Rs.Textures().IsBindlessEnabled())
    {
        f.Down();
        GTEST_SKIP() << "Bindless unavailable — PackMaterialSSBO is gated on it";
    }
    {
        // Two registered materials -> materialCount 2 folded into every pack.
        const GUID guidA = GUID::Generate();
        const GUID guidB = GUID::Generate();
        Material* matA = RegisterPackGateMaterial(f.Rs, guidA, "PackGateA");
        Material* matB = RegisterPackGateMaterial(f.Rs, guidB, "PackGateB");
        ASSERT_NE(matA, nullptr);
        ASSERT_NE(matB, nullptr);

        // One simulated frame: the render-loop priming idiom (BeginWorldDrawFrame
        // -> pool.BeginFrame -> BuildWorldBatchKeys) followed by the pack. Driving
        // pool.BeginFrame with an incrementing counter steps the ring one slot per
        // call, exactly as a changing device frame index does at runtime.
        uint32_t frameCounter = 0;
        auto RunFrame = [&]()
        {
            f.Rs.BeginWorldDrawFrame();
            f.Rs.GetPerFrameWritePool().BeginFrame(frameCounter++);
            f.Rs.BuildWorldBatchKeys();
            f.Rs.Materials().FinalizeFrameBuffers();
        };

        // The pack stamp is per RING SLOT, and PerFrameWritePool sizes MaterialParams
        // deeper than the device paces (it is filled in the update phase), so a cycle
        // that must reach every slot counts slots, not frames in flight. Counted by
        // stepping the pool alone once round the ring, which packs nothing.
        auto& pool = f.Rs.GetPerFrameWritePool();
        pool.BeginFrame(frameCounter++);
        const uint32_t slots = Testing::RotateBackToCurrentSlot(
            pool, FrameWriteUsage::MaterialParams, [&] { pool.BeginFrame(frameCounter++); });
        ASSERT_GT(slots, f.Device->GetFramesInFlight())
            << "an update-phase ring must be deeper than the device's pacing";

        // First cycle: every slot's stored stamp starts at 0 while the live stamp is
        // non-zero, so each slot packs once — the count advances.
        const uint64_t before = f.Rs.Materials().GetMaterialSSBOPackCount();
        for (uint32_t i = 0; i < slots; ++i)
            RunFrame();
        const uint64_t afterFirstCycle = f.Rs.Materials().GetMaterialSSBOPackCount();
        EXPECT_GT(afterFirstCycle, before)
            << "pack count must advance over the first full ring cycle";

        // Idle frames: every slot already holds a byte-identical pack at the same
        // {buffer, offset}, so the skip fires and the count FREEZES.
        for (uint32_t i = 0; i < slots * 2u; ++i)
            RunFrame();
        EXPECT_EQ(f.Rs.Materials().GetMaterialSSBOPackCount(), afterFirstCycle)
            << "pack count must freeze while idle (the R0.1 skip gate)";

        // A property edit routes through MarkDirty and bumps the global content
        // epoch, busting the stamp -> the count advances one more ring cycle then
        // re-freezes. roughness is a statically-seeded schema lane, so the setter
        // works without shader reflection (headless).
        matA->SetFloat(HashStringId("roughness"), 0.42f);
        for (uint32_t i = 0; i < slots; ++i)
            RunFrame();
        const uint64_t afterEdit = f.Rs.Materials().GetMaterialSSBOPackCount();
        EXPECT_GT(afterEdit, afterFirstCycle)
            << "a MarkDirty (property edit) must bust the pack-skip stamp";
        for (uint32_t i = 0; i < slots * 2u; ++i)
            RunFrame();
        EXPECT_EQ(f.Rs.Materials().GetMaterialSSBOPackCount(), afterEdit)
            << "pack count must re-freeze once the edit is packed into every slot";

        // Unregister takes the owner of a row away (pre-unregister callback) ->
        // another repack cycle.
        f.Rs.Materials().Registry().Unregister(guidB);
        for (uint32_t i = 0; i < slots; ++i)
            RunFrame();
        EXPECT_GT(f.Rs.Materials().GetMaterialSSBOPackCount(), afterEdit)
            << "an unregister must end the pack skip";
    }
    f.Down();
}

// A property edit rewrites only the edited material's row in each ring slot,
// and every row still holds its material's current bytes. Animating one
// material per frame must not cost a copy of the whole material table.
TEST(RenderServicesRGPassTests, MaterialParamsRepackWritesOnlyTheChangedRow)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    if (!f.Rs.Textures().IsBindlessEnabled())
    {
        f.Down();
        GTEST_SKIP() << "Bindless unavailable — PackMaterialSSBO is gated on it";
    }
    {
        std::vector<Material*> materials;
        std::vector<GUID> guids;
        for (int i = 0; i < 4; ++i)
        {
            guids.push_back(GUID::Generate());
            materials.push_back(RegisterPackGateMaterial(f.Rs, guids.back(), "DeltaPack"));
            ASSERT_NE(materials.back(), nullptr);
        }

        uint32_t frameCounter = 0;
        // A ring slot grows only before the first allocation of its frame.
        auto RunFrame = [&](size_t reservedBytes = 0u)
        {
            f.Rs.BeginWorldDrawFrame();
            f.Rs.GetPerFrameWritePool().BeginFrame(frameCounter++);
            ASSERT_TRUE(f.Rs.GetPerFrameWritePool().Reserve(FrameWriteUsage::MaterialParams, reservedBytes));
            f.Rs.BuildWorldBatchKeys();
            f.Rs.Materials().FinalizeFrameBuffers();
        };
        auto& pool = f.Rs.GetPerFrameWritePool();
        pool.BeginFrame(frameCounter++);
        const uint32_t slots = Testing::RotateBackToCurrentSlot(
            pool, FrameWriteUsage::MaterialParams, [&] { pool.BeginFrame(frameCounter++); });

        // Each packed row must equal its material's parameter bytes.
        auto ExpectRowsMatchMaterials = [&](const char* when)
        {
            const auto packed = f.Rs.Materials().PackedMaterialParams();
            const size_t stride = kMaterialEntryStride;
            const auto* base = static_cast<const uint8_t*>(f.Device->MapBuffer(packed.Buffer));
            ASSERT_NE(base, nullptr);
            for (const Material* mat : materials)
            {
                const size_t bytes = std::min<size_t>(mat->GetCacheSize(), kMaterialParamBytes);
                const uint8_t* row = base + packed.Offset + mat->GetGpuSceneMaterialIndex() * stride;
                EXPECT_EQ(std::memcmp(row, mat->GetCacheData(), bytes), 0)
                    << mat->GetName() << " row differs from its material " << when;
                uint32_t varianceIndex = 0;
                std::memcpy(&varianceIndex, row + kNormalVarianceIndexOffset, sizeof(varianceIndex));
                EXPECT_EQ(varianceIndex, mat->GetNormalVarianceIndex())
                    << mat->GetName() << " row's normal-variance lane differs from its material " << when;
            }
            f.Device->UnmapBuffer(packed.Buffer);
        };

        for (uint32_t i = 0; i < slots; ++i)
            RunFrame();
        const uint64_t afterFirstCycle = f.Rs.Materials().GetMaterialSSBORowWriteCount();
        ASSERT_GT(afterFirstCycle, 0u) << "the first cycle packs every slot in full";

        materials[1]->SetFloat(HashStringId("roughness"), 0.37f);
        for (uint32_t i = 0; i < slots; ++i)
        {
            RunFrame();
            ExpectRowsMatchMaterials("after the edit");
        }
        EXPECT_EQ(f.Rs.Materials().GetMaterialSSBORowWriteCount() - afterFirstCycle, slots)
            << "one edited material must rewrite one row per ring slot";

        // Idle frames write nothing.
        const uint64_t afterEdit = f.Rs.Materials().GetMaterialSSBORowWriteCount();
        for (uint32_t i = 0; i < slots * 2u; ++i)
            RunFrame();
        EXPECT_EQ(f.Rs.Materials().GetMaterialSSBORowWriteCount(), afterEdit);

        // The packed bytes of the current slot's row for `mat`: parameters,
        // texture indices, UV transforms, sampler word and the zeroed tail.
        auto CopyRow = [&](const Material* mat)
        {
            const auto packed = f.Rs.Materials().PackedMaterialParams();
            const auto* base = static_cast<const uint8_t*>(f.Device->MapBuffer(packed.Buffer));
            std::vector<uint8_t> row(kMaterialEntryStride);
            if (base)
            {
                const uint8_t* src =
                    base + packed.Offset + mat->GetGpuSceneMaterialIndex() * kMaterialEntryStride;
                std::memcpy(row.data(), src, row.size());
                f.Device->UnmapBuffer(packed.Buffer);
            }
            return row;
        };

        // A UV-transform edit, packed as a delta. Every slot's rows are kept to
        // compare with the full pack that follows.
        materials[2]->SetTextureTransform(TextureSlot::kAlbedo, 2.0f, 3.0f, 0.25f, 0.5f);
        std::vector<std::vector<std::vector<uint8_t>>> deltaRows(slots);
        for (uint32_t i = 0; i < slots; ++i)
        {
            RunFrame();
            const uint32_t slot = pool.GetCurrentSlot(FrameWriteUsage::MaterialParams);
            ASSERT_LT(slot, slots);
            for (int m = 0; m < 3; ++m)
                deltaRows[slot].push_back(CopyRow(materials[m]));
        }
        EXPECT_EQ(f.Rs.Materials().GetMaterialSSBORowWriteCount() - afterEdit, slots)
            << "a UV-transform edit must rewrite one row per ring slot";
        const uint64_t afterTransformEdit = f.Rs.Materials().GetMaterialSSBORowWriteCount();

        // A new material and a freed index write their own row alone. The new material takes the freed row.
        const uint32_t freedRow = materials[3]->GetGpuSceneMaterialIndex();
        f.Rs.Materials().Registry().Unregister(guids[3]);
        materials.pop_back();
        for (uint32_t i = 0; i < slots; ++i)
        {
            RunFrame();
            ExpectRowsMatchMaterials("after an unregister");
        }
        EXPECT_EQ(f.Rs.Materials().GetMaterialSSBORowWriteCount() - afterTransformEdit, slots)
            << "a freed index must rewrite one row per ring slot";
        uint64_t rowsBefore = f.Rs.Materials().GetMaterialSSBORowWriteCount();
        for (const char* const name : {"TakesTheFreedRow", "AddsARow"})
        {
            materials.push_back(RegisterPackGateMaterial(f.Rs, GUID::Generate(), name));
            ASSERT_NE(materials.back(), nullptr);
            for (uint32_t i = 0; i < slots; ++i)
            {
                RunFrame();
                ExpectRowsMatchMaterials(name);
            }
            const uint64_t rows = f.Rs.Materials().GetMaterialSSBORowWriteCount();
            EXPECT_EQ(rows - rowsBefore, slots) << name << ": a new material must write one row per ring slot";
            rowsBefore = rows;
        }
        EXPECT_EQ(materials[3]->GetGpuSceneMaterialIndex(), freedRow);

        // A material that takes a row in the frame that frees it can have the revision that each slot packed.
        materials[3]->SetFloat(HashStringId("roughness"), 0.9f);
        for (uint32_t i = 0; i < slots; ++i)
            RunFrame();
        const uint32_t packedRevision = materials[3]->GetContentRevision();
        f.Rs.Materials().Registry().Unregister(materials[3]->GetGuid());
        materials[3] = RegisterPackGateMaterial(f.Rs, GUID::Generate(), "ReplacesInOneFrame");
        ASSERT_NE(materials[3], nullptr);
        materials[3]->SetFloat(HashStringId("roughness"), 0.2f);
        ASSERT_EQ(materials[3]->GetGpuSceneMaterialIndex(), freedRow);
        ASSERT_EQ(materials[3]->GetContentRevision(), packedRevision) << "premise: equal revisions";
        for (uint32_t i = 0; i < slots; ++i)
        {
            RunFrame();
            ExpectRowsMatchMaterials("after a replacement in one frame");
        }
        rowsBefore = f.Rs.Materials().GetMaterialSSBORowWriteCount();

        // A larger ring slot is a new buffer, so each slot packs in full again, and every row must be byte-identical to
        // its delta-packed bytes.
        const size_t largerSlot = 2u * pool.GetCapacity(FrameWriteUsage::MaterialParams);
        for (uint32_t i = 0; i < slots; ++i)
        {
            RunFrame(largerSlot);
            ExpectRowsMatchMaterials("after the ring grew");
            const uint32_t slot = pool.GetCurrentSlot(FrameWriteUsage::MaterialParams);
            ASSERT_LT(slot, slots);
            for (int m = 0; m < 3; ++m)
                EXPECT_EQ(CopyRow(materials[m]), deltaRows[slot][m])
                    << materials[m]->GetName() << " in ring slot " << slot
                    << ": the delta pack and the full pack wrote different bytes";
        }
        EXPECT_GE(f.Rs.Materials().GetMaterialSSBORowWriteCount() - rowsBefore,
                  static_cast<uint64_t>(slots) * materials.size())
            << "a new buffer must be packed with every row of every slot";
    }
    f.Down();
}

// A material table that outgrows the MaterialParams ring slot grows the slot in
// the frame that needs it: no frame shades from the fallback row while the
// grow cap still covers the table (a folder of models registering theirs
// crosses the starting size mid-session).
TEST(RenderServicesRGPassTests, MaterialParamsGrowInTheFrameThatNeedsIt)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    if (!f.Rs.Textures().IsBindlessEnabled())
    {
        f.Down();
        GTEST_SKIP() << "Bindless unavailable — PackMaterialSSBO is gated on it";
    }
    {
        uint32_t frameCounter = 0;
        auto RunFrame = [&]()
        {
            f.Rs.BeginWorldDrawFrame();
            f.Rs.GetPerFrameWritePool().BeginFrame(frameCounter++);
            f.Rs.BuildWorldBatchKeys();
            f.Rs.Materials().FinalizeFrameBuffers();
        };

        std::vector<GUID> guids;
        for (int i = 0; i < 2; ++i)
        {
            guids.push_back(GUID::Generate());
            ASSERT_NE(RegisterPackGateMaterial(f.Rs, guids.back(), "GrowSeed"), nullptr);
        }
        RunFrame();
        const size_t stride = f.Rs.Materials().PackedMaterialParams().Size / 2u;
        ASSERT_GT(stride, 0u);

        const size_t capacity =
            f.Rs.GetPerFrameWritePool().GetCapacity(FrameWriteUsage::MaterialParams);
        const size_t grownCount = capacity / stride + 1u;
        for (size_t i = guids.size(); i < grownCount; ++i)
        {
            guids.push_back(GUID::Generate());
            ASSERT_NE(RegisterPackGateMaterial(f.Rs, guids.back(), "GrowFill"), nullptr);
        }

        RunFrame();
        EXPECT_EQ(f.Rs.Materials().GetMaterialParamsOverflowCount(), 0u)
            << "a table under the grow cap must never shade from the fallback row";
        EXPECT_EQ(f.Rs.Materials().PackedMaterialParams().Size, grownCount * stride)
            << "the frame that outgrows the slot must publish the full table";
    }
    f.Down();
}

// A table past the grow cap cannot fit, so PackMaterialSSBO counts the frame
// and binds the app-lifetime fallback row rather than keeping a ring handle.
// That row carries the TextureService's unassigned slot defaults, never zeros
// (bindless index 0 is the "not set" sentinel, so a zeroed row would shade
// every slot of every draw in the scene from element 0).
TEST(RenderServicesRGPassTests, MaterialParamsPastTheGrowCapFallBack)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    if (!f.Rs.Textures().IsBindlessEnabled())
    {
        f.Down();
        GTEST_SKIP() << "Bindless unavailable — PackMaterialSSBO is gated on it";
    }
    {
        // Re-initialize the pool with no MaterialParams headroom: its grow cap
        // is its starting size. MaterialSystem holds the pool by address, so
        // the re-initialized object is the one it allocates from.
        PerFrameWritePoolConfig capped{};
        capped.FramesInFlight = std::max(1u, f.Device->GetFramesInFlight());
        const size_t ssboAlign = std::max<size_t>(
            16, f.Device->GetCapabilities().minStorageBufferOffsetAlignment);
        for (auto& usage : capped.usages)
        {
            if (usage.bufferUsage == BufferUsage::Storage)
                usage.alignment = std::max(usage.alignment, ssboAlign);
        }
        auto& materialParams =
            capped.usages[static_cast<uint32_t>(FrameWriteUsage::MaterialParams)];
        materialParams.maxCapacityBytes = materialParams.capacityBytes;
        f.Rs.GetPerFrameWritePool().Shutdown();
        ASSERT_TRUE(f.Rs.GetPerFrameWritePool().Initialize(f.Device.get(), capped));

        uint32_t frameCounter = 0;
        auto RunFrame = [&]()
        {
            f.Rs.BeginWorldDrawFrame();
            f.Rs.GetPerFrameWritePool().BeginFrame(frameCounter++);
            f.Rs.BuildWorldBatchKeys();
            f.Rs.Materials().FinalizeFrameBuffers();
        };

        std::vector<GUID> guids;
        for (int i = 0; i < 2; ++i)
        {
            guids.push_back(GUID::Generate());
            ASSERT_NE(RegisterPackGateMaterial(f.Rs, guids.back(), "OverflowSeed"), nullptr);
        }
        RunFrame();
        const auto packed = f.Rs.Materials().PackedMaterialParams();
        const size_t stride = packed.Size / 2u;
        ASSERT_GT(stride, 0u);
        ASSERT_EQ(f.Rs.Materials().GetMaterialParamsOverflowCount(), 0u);

        const size_t overflowCount = materialParams.capacityBytes / stride + 1u;
        for (size_t i = guids.size(); i < overflowCount; ++i)
        {
            guids.push_back(GUID::Generate());
            ASSERT_NE(RegisterPackGateMaterial(f.Rs, guids.back(), "OverflowFill"), nullptr);
        }

        RunFrame();
        EXPECT_EQ(f.Rs.Materials().GetMaterialParamsOverflowCount(), 1u)
            << "the frame that does not fit must be counted, not silently dropped";

        const auto afterOverflow = f.Rs.Materials().PackedMaterialParams();
        EXPECT_FALSE(afterOverflow.Buffer == packed.Buffer)
            << "the previous frame's ring binding must not be silently reused";
        EXPECT_EQ(afterOverflow.Size, stride)
            << "the overflow frame must publish the single fallback row";

        // The fallback row is what the whole scene shades from on an overflow
        // frame, so its texture indices must be the TextureService defaults.
        // Zero is the reserved bindless index: its element shows white in every
        // slot, not the slot's own default. The buffer is host-visible and
        // persistently mapped (RenderServices creates it as an upload buffer).
        {
            const auto& textures = f.Rs.Textures();
            const uint32_t white = textures.DefaultWhiteBindlessIndex();
            const uint32_t flatNormal = textures.DefaultFlatNormalBindlessIndex();
            const uint32_t black = textures.DefaultBlackBindlessIndex();
            ASSERT_NE(white, 0u) << "TextureService defaults must exist before this pin means anything";
            ASSERT_NE(flatNormal, 0u);
            ASSERT_NE(black, 0u);
            const uint32_t expected[8] = {white, flatNormal, white, white,
                                          white, flatNormal, white, black};

            void* mapped = f.Device->MapBuffer(afterOverflow.Buffer);
            ASSERT_NE(mapped, nullptr) << "the fallback row must be readable to be checked";
            uint32_t actual[8]{};
            std::memcpy(actual,
                        static_cast<const uint8_t*>(mapped) + kMaterialParamBytes,
                        sizeof(actual));
            f.Device->UnmapBuffer(afterOverflow.Buffer);
            for (uint32_t slot = 0; slot < 8u; ++slot)
            {
                EXPECT_EQ(actual[slot], expected[slot])
                    << "fallback row texture slot " << slot
                    << " must hold a written bindless descriptor, not the reserved index 0";
            }
        }
    }
    f.Down();
}

// Every frame before the first pack binds the fallback row too (a host that renders
// before MaterialSystem::FinalizeFrameBuffers runs, such as a staging view's first
// frames). Its texture indices are the TextureService defaults from the start, not
// zeros that send every slot of every draw to bindless element 0.
TEST(RenderServicesRGPassTests, MaterialParamsFallbackRowHoldsTheDefaultsBeforeTheFirstPack)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    if (!f.Rs.Textures().IsBindlessEnabled())
    {
        f.Down();
        GTEST_SKIP() << "Bindless unavailable: the texture-index lane is unread";
    }
    ASSERT_EQ(f.Rs.Materials().GetMaterialSSBOPackCount(), 0u) << "this test reads the row before any pack";
    const auto fallback = f.Rs.Materials().PackedMaterialParams();
    ASSERT_TRUE(fallback.Buffer.IsValid());
    ASSERT_EQ(fallback.Size, static_cast<size_t>(kMaterialEntryStride)) << "binding 13 holds the single fallback row";

    const auto& textures = f.Rs.Textures();
    const uint32_t white = textures.DefaultWhiteBindlessIndex();
    const uint32_t flatNormal = textures.DefaultFlatNormalBindlessIndex();
    const uint32_t black = textures.DefaultBlackBindlessIndex();
    ASSERT_NE(white, 0u);
    ASSERT_NE(flatNormal, 0u);
    ASSERT_NE(black, 0u);
    const uint32_t expected[8] = {white, flatNormal, white, white, white, flatNormal, white, black};

    void* mapped = f.Device->MapBuffer(fallback.Buffer);
    ASSERT_NE(mapped, nullptr) << "the fallback row must be readable to be checked";
    uint32_t actual[8]{};
    std::memcpy(actual, static_cast<const uint8_t*>(mapped) + kMaterialParamBytes, sizeof(actual));
    f.Device->UnmapBuffer(fallback.Buffer);
    for (uint32_t slot = 0; slot < 8u; ++slot)
        EXPECT_EQ(actual[slot], expected[slot]) << "fallback row texture slot " << slot << " before the first pack";
    f.Down();
}

// The DDGI glossy resolve's declared set must cover its bound set on the arm
// where the lobes are OFF. Both kernels are one variant with the lobe flag as a
// UBO field / push constant, so the two passes bind Rough, Glossy, RoughBlur and
// GlossyBlur on every frame; a storage image that is bound but declared by no
// pass never leaves Undefined, and each dispatch binding it is a layout error.
// A default volume gives GlossyLobesActive() == false, which is exactly that arm
// — and the default DDGI configuration.
//
// Declaration-only, like the other read-set pins here: the contract lives in the
// builder lambdas, and the graph records it before anything executes.
TEST(RenderServicesRGPassTests, GlossyResolveDeclaresTheLobeTargetsItBindsWithLobesOff)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    // Exercise the non-aliasing device contract on this real Vulkan device.
    // Native alias reuse and placeholder dimensions are covered separately by
    // RenderPipelineDeclareTests.DdgiInactiveLobesRespectStorageAliasingCapability.
    auto& caps = const_cast<RenderingDeviceCapabilities&>(f.Device->GetCapabilities());
    struct RestoreAliasingCapability
    {
        bool& Value;
        bool Previous;
        ~RestoreAliasingCapability() { Value = Previous; }
    } restore{caps.supportsAliasedStorageTextureBindings,
              caps.supportsAliasedStorageTextureBindings};
    caps.supportsAliasedStorageTextureBindings = false;
    Rendering::GPUScene* const gpuScene = f.Rs.GetGPUScene();
    if (!gpuScene)
    {
        f.Down();
        GTEST_SKIP() << "RenderServices published no GPUScene on this device, so "
                        "DDGIProbeFeature::Initialize cannot run — the declaration "
                        "contract is unchecked on this machine";
    }
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);

        auto& ddgi = f.Rs.EnsureFeature<DDGIProbeFeature>();
        ASSERT_TRUE(ddgi.Initialize(f.Device.get(), /*sceneAS=*/nullptr, gpuScene,
                                    &f.Rs.GetMeshGPURegistry(), &f.Rs.Materials()));
        ASSERT_FALSE(ddgi.GlossyLobesActive())
            << "a default volume must leave the lobes off — that is the arm under test";

        BufferDesc viewParamsDesc{};
        viewParamsDesc.size = 1024;
        viewParamsDesc.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        viewParamsDesc.memoryUsage = BufferMemoryUsage::Upload;
        viewParamsDesc.debugName = "RGTDDGI.ViewParams";
        const BufferHandle viewParams = f.Device->CreateBuffer(viewParamsDesc);
        ASSERT_TRUE(viewParams.IsValid());

        // The resolve reconstructs positions from a 1-sample sampled depth and
        // declines outright on an MSAA one, so the depth's sample count is part
        // of reaching the code under test.
        const RenderGraph::RGTexture viewDepth =
            frame.ImportPersistentTexture("RGTDDGI.Depth", DepthTargetDesc());
        constexpr uint32_t kRenderWidth = 64;
        constexpr uint32_t kRenderHeight = 64;
        constexpr uint32_t kViewId = 0;

        RenderGraph::RGTexture rough{};
        RenderGraph::RGTexture glossy{};
        RenderGraph::RGTexture irradiance{};
        RenderGraph::RGTexture shadingNormal{};
        ASSERT_TRUE(ddgi.DeclareGlossyResolveForView(
            frame, f.Rs, viewParams, 0, viewParamsDesc.size, viewDepth, kRenderWidth, kRenderHeight,
            kViewId, /*viewExposureScale=*/1.0f, "DDGIGlossyResolve", rough, glossy, irradiance,
            shadingNormal))
            << "the resolve declares unconditionally on a 1-sample depth; a decline here means "
               "a shaderpkg did not stage next to the test binary, not that lobes are off";

        const RenderGraph::RGGraph& g = frame.Graph();
        const RenderGraph::RGPassId resolvePass = PassIdByName(g, "DDGIGlossyResolve");
        const RenderGraph::RGPassId blurPass = PassIdByName(g, "DDGIGlossyResolveBlur");
        ASSERT_NE(resolvePass, RenderGraph::kInvalidId);
        ASSERT_NE(blurPass, RenderGraph::kInvalidId);

        const std::string suffix = "." + std::to_string(kViewId);
        const RenderGraph::RGResourceId roughId =
            ResourceIdByName(g, "DDGIGlossyResolve.Rough" + suffix);
        const RenderGraph::RGResourceId glossyId =
            ResourceIdByName(g, "DDGIGlossyResolve.Glossy" + suffix);
        const RenderGraph::RGResourceId roughBlurId =
            ResourceIdByName(g, "DDGIGlossyResolve.RoughBlur" + suffix);
        const RenderGraph::RGResourceId glossyBlurId =
            ResourceIdByName(g, "DDGIGlossyResolve.GlossyBlur" + suffix);
        ASSERT_NE(roughId, RenderGraph::kInvalidId)
            << "Rough is bound as uResolveRough and uRoughIn but no pass declares it";
        ASSERT_NE(glossyId, RenderGraph::kInvalidId)
            << "Glossy is bound as uResolveGlossy and uGlossyIn but no pass declares it";
        ASSERT_NE(roughBlurId, RenderGraph::kInvalidId)
            << "RoughBlur is bound as uRoughOut but no pass declares it";
        ASSERT_NE(glossyBlurId, RenderGraph::kInvalidId)
            << "GlossyBlur is bound as uGlossyOut but no pass declares it";

        EXPECT_TRUE(g.HasWriteAccess(resolvePass, roughId))
            << "the resolve binds uResolveRough as a storage image every frame";
        EXPECT_TRUE(g.HasWriteAccess(resolvePass, glossyId))
            << "the resolve binds uResolveGlossy as a storage image every frame";
        EXPECT_TRUE(g.HasReadAccess(blurPass, roughId))
            << "the blur samples uRoughIn every frame";
        EXPECT_TRUE(g.HasReadAccess(blurPass, glossyId))
            << "the blur samples uGlossyIn every frame";
        EXPECT_TRUE(g.HasWriteAccess(blurPass, roughBlurId))
            << "the blur binds uRoughOut as a storage image every frame";
        EXPECT_TRUE(g.HasWriteAccess(blurPass, glossyBlurId))
            << "the blur binds uGlossyOut as a storage image every frame";

        // What the world pass samples is the blurred pair, so the published
        // handles must be the resources the blur declared its writes on.
        EXPECT_EQ(rough.Id, roughBlurId);
        EXPECT_EQ(glossy.Id, glossyBlurId);

        f.Device->DestroyBuffer(viewParams);
    }
    f.Down();
}

namespace
{

// Declares a view's depth prepass, MSAA world pass with its color resolve, and depth recover pass, and returns the
// names of the four passes in that order.
std::vector<std::string> DeclareWorldPassNames(RsFixture& f, RenderGraph::RGFrame& frame, ViewId viewId)
{
    constexpr uint32_t kSamples = 4;
    const std::string prefix = "KeptNames.View" + std::to_string(static_cast<uint32_t>(viewId));
    TextureDesc colorDesc = ColorTargetDesc(kSamples);
    colorDesc.usage |= static_cast<uint32_t>(TextureUsage::ShaderResource);
    TextureDesc depthDesc = DepthTargetDesc();
    depthDesc.sampleCount = kSamples;
    const RenderGraph::RGTexture color = frame.ImportPersistentTexture((prefix + ".Color").c_str(), colorDesc);
    const RenderGraph::RGTexture resolve =
        frame.ImportPersistentTexture((prefix + ".Resolve").c_str(), ColorTargetDesc());
    const RenderGraph::RGTexture depth = frame.ImportPersistentTexture((prefix + ".Depth").c_str(), depthDesc);
    const RenderGraph::RGPass prepass = f.Rs.AddWorldDepthPrepassForView(frame, viewId, depth, 0.0f);
    const RenderGraph::RGPass recover = f.Rs.AddWorldDepthRecoverPassForView(frame, viewId, depth);
    RenderServices::WorldPassTargetsRG targets{};
    targets.Color = color;
    targets.Resolve = resolve;
    targets.Depth = depth;
    const RenderServices::WorldPassRG world = f.Rs.AddWorldPassForView(frame, viewId, targets);
    frame.MarkOutput(world.EffectiveColor);
    RenderGraph::RGPass resolvePass{};
    for (const RenderGraph::RGAttachmentRec& rec : frame.Attachments())
        if (rec.Tex == resolve.Id)
            resolvePass.Id = rec.Pass;
    std::vector<std::string> names;
    for (const RenderGraph::RGPass pass : {prepass, world.Pass, resolvePass, recover})
        names.emplace_back(pass.IsValid() ? frame.Graph().PassName(pass.Id) : "(no pass)");
    return names;
}

// Allocates "RGPassTestViewB" on the fixture view's camera, with the default layers and cleared targets.
ViewId AllocateViewB(RsFixture& f)
{
    CameraId cameraId{};
    for (const ViewDesc& v : f.Rs.Views().GetViews())
        if (v.id == f.View)
            cameraId = v.cameraId;
    const ViewId viewB = f.Rs.Views().AllocateView("RGPassTestViewB", cameraId);
    f.Rs.Views().SetViewRenderLayerMask(viewB, GameEngine::Rendering::RenderLayerMask::Default());
    Rendering::ViewClearConfig clear{};
    clear.clearColor = true;
    clear.clearDepth = true;
    f.Rs.Views().SetViewTargets(viewB, 0, 0, 0, clear);
    return viewB;
}

} // namespace

// Each view's depth prepass, world pass, color resolve and depth recover pass take that view's names, in the first
// frame and in the next frame, where RenderServices reads the names it kept.
TEST(RenderServicesRGPassTests, WorldAndDepthPassesTakeTheirViewsKeptNamesInEachFrame)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    const ViewId viewB = AllocateViewB(f);
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        for (uint64_t frameIndex = 0; frameIndex < 2; ++frameIndex)
        {
            frame.BeginFrame(frameIndex);
            f.Rs.BeginWorldDrawFrame();
            f.Rs.BuildWorldBatchKeys();
            for (const auto& [viewId, viewName] :
                 {std::pair{f.View, "RGPassTestView"}, std::pair{viewB, "RGPassTestViewB"}})
            {
                const std::string tag = std::string(viewName) + "#" + std::to_string(static_cast<uint32_t>(viewId)) + "]";
                EXPECT_EQ(DeclareWorldPassNames(f, frame, viewId),
                          (std::vector<std::string>{"DepthPrepass[" + tag, "RenderEntities[" + tag,
                                                    "RenderEntities[" + tag + ".ColorResolve",
                                                    "DepthPrepass[" + tag + "B"}))
                    << "frame " << frameIndex;
            }
            frame.Execute();
            f.Device->WaitForIdle();
        }
    }
    f.Down();
}

// A view's sky backdrop mark, shadow sampler and frame graph values hold for the frame that set them and read as
// unset in the next frame. A released view's entries are erased, and another view's stay.
TEST(RenderServicesRGPassTests, AViewsPerFrameMarksHoldForTheirFrameAndAReleasedViewsAreErased)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    const ViewId viewB = AllocateViewB(f);
    auto& views = f.Rs.Views();
    FramePools pools(f.Device.get());
    for (uint64_t frameIndex = 0; frameIndex < 2; ++frameIndex)
    {
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(frameIndex);
        f.Rs.BeginWorldDrawFrame();
        EXPECT_FALSE(views.IsViewSkyBackdropScheduled(f.View)) << "frame " << frameIndex << ": an earlier mark holds";
        EXPECT_EQ(views.GetViewShadowResources(f.View), nullptr) << "frame " << frameIndex;
        EXPECT_FALSE(RenderServicesTestAccess::HasViewFrameRGFor(f.Rs, frame, f.View)) << "frame " << frameIndex;
        for (const ViewId viewId : {f.View, viewB})
        {
            views.MarkViewSkyBackdropScheduled(viewId);
            views.SetViewShadowSampler(viewId, Rendering::SamplerHandle{});
            RenderServicesTestAccess::TouchViewFrameRG(f.Rs, frame, viewId);
        }
        EXPECT_TRUE(views.IsViewSkyBackdropScheduled(f.View)) << "frame " << frameIndex;
        EXPECT_NE(views.GetViewShadowResources(f.View), nullptr) << "frame " << frameIndex;
        EXPECT_TRUE(RenderServicesTestAccess::HasViewFrameRGFor(f.Rs, frame, f.View)) << "frame " << frameIndex;
        if (frameIndex == 1)
        {
            ASSERT_TRUE(views.ReleaseView(f.View));
            EXPECT_FALSE(views.IsViewSkyBackdropScheduled(f.View)) << "the release left the view's sky backdrop mark";
            EXPECT_EQ(views.GetViewShadowResources(f.View), nullptr) << "the release left the view's shadow sampler";
            EXPECT_FALSE(RenderServicesTestAccess::KeepsViewFrameRGOf(f.Rs, f.View))
                << "the release left the view's frame graph values";
            EXPECT_TRUE(views.IsViewSkyBackdropScheduled(viewB)) << "the release of one view erased another's mark";
            EXPECT_NE(views.GetViewShadowResources(viewB), nullptr);
            EXPECT_TRUE(RenderServicesTestAccess::KeepsViewFrameRGOf(f.Rs, viewB));
        }
        frame.Execute();
        f.Device->WaitForIdle();
    }
    f.Down();
}

// A view's frame graph values hold only in the app frame that wrote them. A frame made later at a freed frame's
// address and begun at the same index reads none of them, and a frame that is not begun again reads none of them in
// the next app frame.
TEST(RenderServicesRGPassTests, AViewsFrameGraphValuesHoldOnlyInTheAppFrameThatWroteThem)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    FramePools pools(f.Device.get());
    std::optional<RenderGraph::RGFrame> slot;
    const RenderGraph::RGFrame* firstFrame = nullptr;
    for (int appFrame = 0; appFrame < 2; ++appFrame)
    {
        RenderGraph::RGFrame& frame = slot.emplace(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        if (appFrame == 0)
            firstFrame = &frame;
        ASSERT_EQ(&frame, firstFrame) << "precondition: both frames have one address";
        frame.BeginFrame(0);
        f.Rs.BeginWorldDrawFrame();
        EXPECT_FALSE(RenderServicesTestAccess::HasViewFrameRGFor(f.Rs, frame, f.View))
            << "app frame " << appFrame << ": the values of a freed frame at this address and index read as live";
        RenderServicesTestAccess::TouchViewFrameRG(f.Rs, frame, f.View);
        EXPECT_TRUE(RenderServicesTestAccess::HasViewFrameRGFor(f.Rs, frame, f.View)) << "app frame " << appFrame;
        frame.Execute();
        f.Device->WaitForIdle();
        slot.reset();
    }
    RenderGraph::RGFrame& frame = slot.emplace(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(1);
    f.Rs.BeginWorldDrawFrame();
    RenderServicesTestAccess::TouchViewFrameRG(f.Rs, frame, f.View);
    frame.Execute();
    f.Device->WaitForIdle();
    f.Rs.BeginWorldDrawFrame();
    EXPECT_FALSE(RenderServicesTestAccess::HasViewFrameRGFor(f.Rs, frame, f.View))
        << "a frame that is not begun again reads the values of an earlier app frame";
    slot.reset();
    f.Down();
}

// A released view's kept world pass names are erased with the view, and another view's names stay.
TEST(RenderServicesRGPassTests, AReleasedViewsKeptWorldPassNamesAreErased)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    const ViewId viewB = AllocateViewB(f);
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(0);
        f.Rs.BeginWorldDrawFrame();
        f.Rs.BuildWorldBatchKeys();
        DeclareWorldPassNames(f, frame, f.View);
        DeclareWorldPassNames(f, frame, viewB);
        frame.Execute();
        f.Device->WaitForIdle();
    }
    ASSERT_TRUE(RenderServicesTestAccess::KeepsWorldPassNamesOf(f.Rs, f.View)) << "precondition: the names are kept";
    ASSERT_TRUE(f.Rs.Views().ReleaseView(f.View));
    EXPECT_FALSE(RenderServicesTestAccess::KeepsWorldPassNamesOf(f.Rs, f.View))
        << "the view-released handler left the view's world pass names in the table";
    EXPECT_TRUE(RenderServicesTestAccess::KeepsWorldPassNamesOf(f.Rs, viewB))
        << "the release of one view erased the world pass names of another view";
    f.Down();
}

// The slices of one view (the cascades of a shadow view) keep one world pass name each.
TEST(RenderServicesRGPassTests, TwoSlicesOfOneViewKeepTwoWorldPassNames)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    const ViewDesc* view = nullptr;
    for (const ViewDesc& v : f.Rs.Views().GetViews())
        if (v.id == f.View)
            view = &v;
    ASSERT_NE(view, nullptr);
    const std::string tag = "RenderEntities[RGPassTestView#" + std::to_string(static_cast<uint32_t>(f.View)) + "]";
    EXPECT_EQ(RenderServicesTestAccess::WorldPassNameOfSlice(f.Rs, *view, 0), tag + ".Slice0");
    EXPECT_EQ(RenderServicesTestAccess::WorldPassNameOfSlice(f.Rs, *view, 1), tag + ".Slice1")
        << "the second slice of the view took the name of the first slice";
    f.Down();
}

namespace
{

struct ForwardPassDeclare
{
    std::string PassName;
    std::string ColorResolveName;
    uint64_t Allocations = 0;
};

// Declares a forward command pass `passName` of one command on its own MSAA color with a resolve, and returns the names
// of the pass and its color resolve pass, with the allocations of the declare call alone.
ForwardPassDeclare DeclareForwardPass(RsFixture& f, RenderGraph::RGFrame& frame, ViewId viewId, const char* passName)
{
    constexpr uint32_t kSamples = 4;
    const std::string prefix = "ForwardNames." + std::string(passName) + ".View" +
                               std::to_string(static_cast<uint32_t>(viewId));
    TextureDesc depthDesc = DepthTargetDesc();
    depthDesc.sampleCount = kSamples;
    RenderServices::WorldPassTargetsRG targets{};
    targets.Color = frame.ImportPersistentTexture((prefix + ".Color").c_str(), ColorTargetDesc(kSamples));
    targets.Resolve = frame.ImportPersistentTexture((prefix + ".Resolve").c_str(), ColorTargetDesc());
    targets.Depth = frame.ImportPersistentTexture((prefix + ".Depth").c_str(), depthDesc);
    const DrawCommand command{};

    ForwardPassDeclare out;
    const Memory::AllocationCountScope declare(Memory::CountWindow::ThisThread);
    const RenderGraph::RGPass pass = f.Rs.AddForwardCommandPassForView(
        frame, viewId, targets, MaterialKeyword::None, std::span<const DrawCommand>(&command, 1), {}, passName);
    out.Allocations = declare.Count();

    RenderGraph::RGPass resolvePass{};
    for (const RenderGraph::RGAttachmentRec& rec : frame.Attachments())
        if (rec.Tex == targets.Resolve.Id)
            resolvePass.Id = rec.Pass;
    out.PassName = pass.IsValid() ? frame.Graph().PassName(pass.Id) : "(no pass)";
    out.ColorResolveName = resolvePass.IsValid() ? frame.Graph().PassName(resolvePass.Id) : "(no pass)";
    return out;
}

} // namespace

// Each world pass keeps the contributor commands it saw, even when the same view emits again.
TEST(RenderServicesRGPassTests, AWarmWorldPassWithForwardCommandsRequestsNoMemory)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        const Rendering::DrawProducerId producer = Rendering::DrawProducerRegistry::Register("Terrain");
        auto handle = f.Rs.RegisterForwardEmit(
            [producer](ForwardEmitContext& ctx)
            {
                DrawCommand cmd{};
                cmd.Producer = producer;
                ctx.Services->EmitForwardCommand(ctx.ViewId, cmd, ForwardDrawDepth::ColourPass);
            });
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        for (uint64_t i = 0; i < 2; ++i)
        {
            frame.BeginFrame(i);
            f.Rs.BeginWorldDrawFrame();
            f.Rs.BuildWorldBatchKeys();
            ASSERT_EQ(f.Rs.GetForwardCommands(f.View).size(), 1u);
            RenderServices::WorldPassTargetsRG targets{};
            targets.Color = frame.ImportPersistentTexture("WorldCommands.Color", ColorTargetDesc());
            targets.Depth = frame.ImportPersistentTexture("WorldCommands.Depth", DepthTargetDesc());
            const Memory::AllocationCountScope declare(Memory::CountWindow::ThisThread);
            const auto world = f.Rs.AddWorldPassForView(frame, f.View, targets);
            const uint64_t allocations = declare.Count();
            ASSERT_TRUE(world.Pass.IsValid());
            if (i != 0 && Memory::Testing::kEngineAllocationsCounted)
                EXPECT_EQ(allocations, 0u);
            frame.DiscardRecordedPasses();
        }
        f.Device->WaitForIdle();
    }
    f.Down();
}

// A warm declare of a forward command pass asks the heap for nothing: the pass keeps its copy of the caller's commands
// in the frame's arena, so each contributor pass of each view costs no allocation on a steady frame.
TEST(RenderServicesRGPassTests, AWarmForwardCommandPassDeclareRequestsNoMemory)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        for (uint64_t frameIndex = 0; frameIndex < 2; ++frameIndex)
        {
            frame.BeginFrame(frameIndex);
            f.Rs.BeginWorldDrawFrame();
            f.Rs.BuildWorldBatchKeys();
            DeclareForwardPass(f, frame, f.View, "Warm"); // the view's first declare in the frame
            const ForwardPassDeclare probe = DeclareForwardPass(f, frame, f.View, "Probe");
            if (frameIndex == 1 && Memory::Testing::kEngineAllocationsCounted)
                EXPECT_EQ(probe.Allocations, 0u) << "a warm forward command pass declare requested heap memory";
        }
        f.Device->WaitForIdle();
    }
    f.Down();
}

// A forward command pass and its color resolve take the names that RenderServices keeps for the view and the caller's
// pass name: a warm declare requests no memory for a name, so a long pass name costs what a short one costs.
TEST(RenderServicesRGPassTests, AForwardCommandPassAndItsColorResolveTakeTheirKeptNames)
{
    RsFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    const ViewId viewB = AllocateViewB(f);
    const std::string tag = "[RGPassTestView#" + std::to_string(static_cast<uint32_t>(f.View)) + "]";
    constexpr const char* kShortName = "F";
    constexpr const char* kLongName = "ForwardCommandNamesProbe";
    {
        FramePools pools(f.Device.get());
        RenderGraph::RGFrame frame(f.Device.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        for (uint64_t frameIndex = 0; frameIndex < 2; ++frameIndex)
        {
            frame.BeginFrame(frameIndex);
            f.Rs.BeginWorldDrawFrame();
            f.Rs.BuildWorldBatchKeys();
            DeclareForwardPass(f, frame, viewB, "Warm"); // the view's first declare in the frame
            DeclareForwardPass(f, frame, f.View, "Warm");
            const ForwardPassDeclare shortName = DeclareForwardPass(f, frame, f.View, kShortName);
            const ForwardPassDeclare longName = DeclareForwardPass(f, frame, f.View, kLongName);
            EXPECT_EQ(shortName.PassName, kShortName + tag) << "frame " << frameIndex;
            EXPECT_EQ(shortName.ColorResolveName, kShortName + tag + ".ColorResolve") << "frame " << frameIndex;
            EXPECT_EQ(longName.PassName, kLongName + tag) << "frame " << frameIndex;
            EXPECT_EQ(longName.ColorResolveName, kLongName + tag + ".ColorResolve") << "frame " << frameIndex;
            if (frameIndex == 1 && Memory::Testing::kEngineAllocationsCounted)
                EXPECT_EQ(longName.Allocations, shortName.Allocations)
                    << "a warm declare builds the forward pass's names again";
        }
        f.Device->WaitForIdle();
    }
    ASSERT_TRUE(RenderServicesTestAccess::KeepsForwardPassNamesOf(f.Rs, f.View)) << "precondition: the names are kept";
    ASSERT_TRUE(f.Rs.Views().ReleaseView(f.View));
    EXPECT_FALSE(RenderServicesTestAccess::KeepsForwardPassNamesOf(f.Rs, f.View))
        << "the view-released handler left the view's forward pass names in the table";
    EXPECT_TRUE(RenderServicesTestAccess::KeepsForwardPassNamesOf(f.Rs, viewB))
        << "the release of one view erased the forward pass names of another view";
    f.Down();
}

// WebGPU answers a map with null until its asynchronous map is done. A ticket whose GPU work is complete
// but whose map is not done yet stays alive and resolves at a later poll. The stub device acts as the
// GPU timeline and the map, so no GPU is needed.
TEST(ReadbackTicket, AMapThatIsNotDoneYetKeepsTheTicket)
{
    RenderGraph::Test::RecordStubDevice device;
    RenderGraph::Test::FramePools pools{&device};
    RenderGraph::RGFrame frame{&device, &pools.Persistent, &pools.Transient, &pools.Ring};

    frame.BeginFrame(0);
    TextureDesc desc{};
    desc.width = 4;
    desc.height = 4;
    desc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    desc.usage =
        static_cast<uint32_t>(TextureUsage::ShaderResource) | static_cast<uint32_t>(TextureUsage::RenderTarget);
    const RenderGraph::RGTexture color = frame.CreateTexture("TicketMapPending.Color", desc);
    frame.AddPass(
        "TicketMapPending.Clear", 0,
        [color](RenderGraph::RGPassBuilder& p) { p.AttachColor(0, color, {.Load = RenderGraph::RGLoadOp::Clear}); },
        [](RenderGraph::RGContext&) {});
    frame.MarkOutput(color);
    const auto ticket = RequestTextureReadbackRG(&device, frame, color, "TicketMapPending");
    ASSERT_TRUE(ticket);
    frame.Execute();
    OnFrameSubmittedReadbacksRG(frame, IDevice::GpuSyncToken{.sem = SemaphoreHandle(1), .value = 1});
    ASSERT_TRUE(ticket->IsStamped());

    device.TimelineReadable = true;
    device.TimelineValue = 1;
    device.MapPending = true;
    ViewReadbackResult result{};
    EXPECT_FALSE(ticket->TryGet(result));
    EXPECT_FALSE(ticket->IsConsumed()) << "a map that is not done yet is not a dead readback";

    device.MapPending = false;
    ASSERT_TRUE(ticket->TryGet(result)) << "the ticket resolves once the map is done";
    EXPECT_EQ(result.width, 4u);
    EXPECT_EQ(result.height, 4u);
}
