// The sky bake that SkyEnvironmentSource::ScheduleBake declares: each frame of a spread bake declares the same
// passes and runs one step. This file does not run the sky node, so it checks passes, queues, plans and written
// cubes, not colors.

#include <gtest/gtest.h>

#include "Engine/Rendering/IEnvironmentSource.h" // complete type for ImageBasedLightingFeature's unique_ptr
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/IrradianceReadbackFeature.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyEnvironmentSource.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Mathematics/Vector3.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SkySystem.h"
#include "TestDeviceHelper.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine::Engine::Renderer
{
struct SkyEnvironmentSourceTestAccess
{
    struct ComputeStep
    {
        const char* Name;
        Rendering::ComputePipelineId SkyEnvironmentSource::* Pipeline;
    };
    static constexpr std::array kComputeSteps = {
        ComputeStep{"mip downsample", &SkyEnvironmentSource::m_MipDownsamplePipelineId},
        ComputeStep{"specular prefilter", &SkyEnvironmentSource::m_SpecularPipelineId},
        ComputeStep{"diffuse convolve", &SkyEnvironmentSource::m_DiffusePipelineId},
    };
};
} // namespace GameEngine::Engine::Renderer

using namespace GameEngine;
using namespace GameEngine::Rendering;
using Engine::Renderer::EnvironmentBakeContext;
using Engine::Renderer::ImageBasedLightingFeature;
using Engine::Renderer::IrradianceReadbackFeature;
using Engine::Renderer::RenderServices;
using Engine::Renderer::SkyEnvironmentSource;
using Engine::Renderer::SkyEnvironmentSourceTestAccess;
using Engine::Renderer::SkyRenderFeature;

namespace
{
// A moving sun bakes once each this many frames.
constexpr uint32_t kBakeFrames = SkyEnvironmentSource::kSpreadBakeFrames;
// A game that writes the time of day 8.6 times a second at 105 frames a second writes it every 12th frame.
constexpr uint32_t kSteppedSunFrames = 12;
// The submissions of a frame whose passes all run on the graphics queue.
constexpr uint32_t kFrameWorkSubmissions = 1;

// What one frame of the bake declared.
struct BakeFrame
{
    uint32_t Declared = 0;        // passes whose name starts with "IBLGen."
    uint32_t Passes = 0;          // of them, the passes that are not idle
    uint32_t FaceCaptures = 0;    // of those, the face captures (each a render pass)
    uint32_t FacePrefilters = 0;  // of those, the passes that prefilter one face
    uint32_t MeterCopies = 0;     // of those, the copies of the irradiance for the light meter
    uint32_t IdlePasses = 0;      // the frame's idle passes (RGFrame::FrameStats::IdlePasses)
    uint32_t BarrierBatches = 0;  // the barrier batches the frame recorded
    uint32_t Submissions = 0;     // the frame's submissions
    bool ReusedPlan = false;    // the frame reused a compiled plan that the graph kept
    bool CompiledPlan = false;  // the frame compiled its graph (RGFrame::FrameStats::CompiledPlans)
    bool WritesFrontPrefilter = false; // a pass writes the prefilter cube that readers sampled at the frame's start
    bool WritesIrradiance = false;     // a pass writes the irradiance cube that readers sample
    bool WritesBackIrradiance = false; // a pass writes the back irradiance cube
};

// The two cubes that a reader binds by handle.
struct FrontCubes
{
    TextureHandle Prefilter;
    TextureHandle Irradiance;
    bool operator==(const FrontCubes&) const = default;
};

class SkyEnvironmentBakeTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
        ASSERT_TRUE(m_Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(m_Device.get()));
        ASSERT_TRUE(m_Services->EnsureFeature<SkyRenderFeature>().Initialize(m_Device.get()));
        m_Persistent = std::make_unique<RenderGraph::RGResourcePool>(m_Device.get());
        m_Transient = std::make_unique<RenderGraph::RGTransientPool>(m_Device.get());
        m_Ring = std::make_unique<RenderGraph::RGUploadRing>(m_Device.get(), 2, 262144);
        m_Frame = std::make_unique<RenderGraph::RGFrame>(m_Device.get(), m_Persistent.get(), m_Transient.get(),
                                                         m_Ring.get());
        // The async compute queue as a device with its own compute family has it, so a bake pass that asks
        // for it would add submissions.
        m_Frame->SetPhysicalQueueMap(RenderGraph::RGFrame::kIdentityQueueMap);
        auto source = std::make_unique<SkyEnvironmentSource>(*m_Services);
        m_Source = source.get();
        Ibl().SetEnvironmentSource(std::move(source));
    }

    void TearDown() override
    {
        m_Frame.reset();
        m_Ring.reset();
        m_Transient.reset();
        m_Persistent.reset();
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        if (m_Device)
            m_Device->Shutdown();
    }

    ImageBasedLightingFeature& Ibl() { return *m_Services->GetFeature<ImageBasedLightingFeature>(); }

    // The cubes that a draw emitted now would bind.
    FrontCubes Cubes() { return {Ibl().GetPrefilterCube(), Ibl().GetIrradianceCube()}; }

    // The part of an app frame that emits the draws, as RenderGraphBuildSystem runs it before the frame graph.
    void EmitDraws()
    {
        m_Services->BeginWorldDrawFrame();
        m_Services->BuildWorldBatchKeys();
    }

    // The sun at `degrees` of elevation, so each angle is another sky.
    void SetSun(float degrees)
    {
        const float radians = degrees * 3.14159265f / 180.0f;
        SkySettings settings{};
        settings.scatteringSunDir = Mathematics::Vector3(std::cos(radians), std::sin(radians), 0.2f).Normalize();
        m_Services->GetFeature<SkyRenderFeature>()->SetSettings(settings, SkySunState{});
    }

    // The frame's own graphics work, kFrameWorkSubmissions alone; a bake pass on another queue adds one. With
    // `otherBake` set it adds a pass that runs on some frames only (as a terrain shadow bake), a second graph.
    static void DeclareFrameWork(RenderGraph::RGFrame& frame, bool otherBake)
    {
        BufferDesc desc{};
        desc.size = 64;
        desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        const RenderGraph::RGBuffer target = frame.CreateBuffer("Test.FrameWork", desc);
        frame.AddPass(
            "Test.FrameWork", PassPhase::kEarlySetup,
            [target](RenderGraph::RGPassBuilder& p) {
                p.Write(target, RenderGraph::RGBufferWrite::Storage);
                p.PreventCulling();
            },
            [](RenderGraph::RGContext&) {});
        if (!otherBake)
            return;
        const RenderGraph::RGBuffer other = frame.CreateBuffer("Test.OtherBake", desc);
        frame.AddPass(
            "Test.OtherBake", PassPhase::kEarlySetup,
            [other](RenderGraph::RGPassBuilder& p) {
                p.Write(other, RenderGraph::RGBufferWrite::Storage);
                p.PreventCulling();
            },
            [](RenderGraph::RGContext&) {});
    }

    // Begins the next graph frame and declares the sky's bake and the frame's own work in it. Alone it is a frame
    // that is dropped after its declaration.
    void DeclareFrame(bool otherBake)
    {
        m_Frame->BeginFrame(m_FrameIndex++);
        EnvironmentBakeContext ctx{};
        ctx.Frame = m_Frame.get();
        ctx.Device = m_Device.get();
        ctx.Feature = &Ibl();
        m_Source->ScheduleBake(ctx);
        DeclareFrameWork(*m_Frame, otherBake);
    }

    // One app frame with one window. The publish comes before the frame graph, as in BuildWorldBatchKeys.
    BakeFrame RunFrame(bool otherBake = false)
    {
        Ibl().PublishFinishedBake();
        return RunWindow(otherBake);
    }

    // Declares, executes and completes one graph with the sky's bake, in a device frame as a window runs it: the
    // device's BeginFrame rewinds the frame slot's transient descriptor sets.
    BakeFrame RunWindow(bool otherBake = false)
    {
        EXPECT_TRUE(m_Device->BeginFrame());
        RenderGraph::RGFrame& frame = *m_Frame;
        const TextureHandle frontPrefilter = Ibl().GetPrefilterCube();
        DeclareFrame(otherBake);
        BakeFrame out;
        const RenderGraph::RGGraph& graph = frame.Graph();
        for (RenderGraph::RGPassId p = 0; p < graph.PassCount(); ++p)
        {
            const std::string_view name = graph.PassName(p) ? graph.PassName(p) : "";
            if (name.rfind("IBLGen.", 0) != 0)
                continue;
            ++out.Declared;
            if (frame.IsPassIdle(p))
                continue;
            ++out.Passes;
            if (name.rfind("IBLGen.SkyCapture.Face", 0) == 0)
                ++out.FaceCaptures;
            if (name.rfind("IBLGen.SpecularPrefilter.Face", 0) == 0)
                ++out.FacePrefilters;
            if (name == "IBLGen.IrradianceReadback")
                ++out.MeterCopies;
        }
        for (RenderGraph::RGResourceId r = 0; r < graph.ResourceCount(); ++r)
        {
            if (graph.ResourceDesc(r).Kind != RenderGraph::RGResourceKind::Texture)
                continue;
            const RenderGraph::RGTexture texture{r};
            const TextureHandle physical = frame.PhysicalTexture(texture);
            for (RenderGraph::RGPassId p = 0; p < graph.PassCount(); ++p)
            {
                if (!graph.HasWriteAccess(p, r) || frame.IsPassIdle(p))
                    continue;
                out.WritesFrontPrefilter |= physical.IsValid() && physical.id == frontPrefilter.id;
                out.WritesIrradiance |= physical.IsValid() && physical.id == Ibl().GetIrradianceCube().id;
                out.WritesBackIrradiance |= physical.IsValid() && physical.id == Ibl().GetIrradianceBackCube().id;
            }
        }
        frame.Execute();
        out.Submissions = frame.Stats().SubmissionsMade;
        out.ReusedPlan = frame.Stats().PlanReuses != 0;
        out.CompiledPlan = frame.Stats().CompiledPlans != 0;
        out.IdlePasses = frame.Stats().IdlePasses;
        out.BarrierBatches = frame.Stats().BarrierBatchesEmitted;
        m_Device->Present();
        m_Device->WaitForIdle();
        return out;
    }

    // Runs frames until the first bake lands (the first frame with a sky bakes whole).
    void BakeFirst()
    {
        SetSun(30.0f);
        const BakeFrame first = RunFrame();
        ASSERT_GT(first.Passes, 0u) << "the first frame with a sky did not bake; the check is void";
        ASSERT_EQ(Ibl().GetBakeCount(), 1u) << "the first bake did not land in its frame";
    }

    // Runs app frames of `windows` windows with a sun that moves each frame: the draws are emitted once, then each
    // window runs the bake node. No window may replace or write the cubes that the frame's draws bind, and the bakes
    // must still be published. One window ran a step before, so the bakes can end in any window.
    void ExpectTheDrawsOfEachFrameKeepTheirCubes(uint32_t windows)
    {
        BakeFirst();
        SetSun(31.0f);
        ASSERT_GT(RunFrame().FaceCaptures, 0u) << "no bake started; the check is void";
        constexpr uint32_t kAppFrames = 16;
        constexpr uint64_t kFewestBakes = 3; // published in these frames, also when a window waits
        const uint64_t bakesBefore = Ibl().GetBakeCount();
        for (uint32_t i = 0; i < kAppFrames; ++i)
        {
            SetSun(31.0f + 0.1f * static_cast<float>(i + 1));
            EmitDraws();
            const FrontCubes drawn = Cubes();
            for (uint32_t w = 0; w < windows; ++w)
            {
                const BakeFrame window = RunWindow();
                EXPECT_EQ(Cubes(), drawn) << "app frame " << i << ": window " << w << " published after the draws";
                EXPECT_FALSE(window.WritesFrontPrefilter || window.WritesIrradiance)
                    << "app frame " << i << ": window " << w << " writes a cube that the draws bind";
            }
        }
        EXPECT_GE(Ibl().GetBakeCount(), bakesBefore + kFewestBakes) << "a finished bake waits forever";
    }

    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<RenderServices> m_Services;
    std::unique_ptr<RenderGraph::RGResourcePool> m_Persistent;
    std::unique_ptr<RenderGraph::RGTransientPool> m_Transient;
    std::unique_ptr<RenderGraph::RGUploadRing> m_Ring;
    std::unique_ptr<RenderGraph::RGFrame> m_Frame;
    SkyEnvironmentSource* m_Source = nullptr; // the feature owns it
    uint64_t m_FrameIndex = 0;
};
} // namespace

// A sun that moves each frame keeps a bake in flight. Over four bakes every frame declares the same bake passes
// and runs one step of them: no frame runs more than one face prefilter, or a face capture and a prefilter
// together; and no bake frame adds a submission to the frame's own graphics work.
TEST_F(SkyEnvironmentBakeTest, ASunThatMovesEachFrameRunsOneStepOfTheBakeAFrame)
{
    BakeFirst();
    uint32_t minDeclared = UINT32_MAX;
    uint32_t maxDeclared = 0;
    uint32_t maxPrefilters = 0;
    uint32_t capturesWithPrefilter = 0;
    uint32_t captureFrames = 0;
    uint32_t maxSubmissions = 0;
    uint32_t minSubmissions = UINT32_MAX;
    constexpr uint32_t kBakes = 4;
    for (uint32_t i = 0; i < kBakes * kBakeFrames; ++i)
    {
        SetSun(30.0f + 0.01f * static_cast<float>(i + 1));
        const BakeFrame frame = RunFrame();
        minDeclared = std::min(minDeclared, frame.Declared);
        maxDeclared = std::max(maxDeclared, frame.Declared);
        maxPrefilters = std::max(maxPrefilters, frame.FacePrefilters);
        capturesWithPrefilter += frame.FaceCaptures != 0 && frame.FacePrefilters != 0 ? 1u : 0u;
        captureFrames += frame.FaceCaptures != 0 ? 1u : 0u;
        maxSubmissions = std::max(maxSubmissions, frame.Submissions);
        minSubmissions = std::min(minSubmissions, frame.Submissions);
    }
    RecordProperty("BakePassesDeclaredAFrame", std::to_string(maxDeclared));
    EXPECT_EQ(minDeclared, maxDeclared) << "the frames of the bake declare different passes";
    EXPECT_EQ(captureFrames, kBakes) << "the faces are not captured once a bake";
    EXPECT_EQ(maxPrefilters, 1u) << "a frame prefilters more than one face, or none ever ran";
    EXPECT_EQ(capturesWithPrefilter, 0u) << "a frame captures the faces and prefilters a face together";
    EXPECT_EQ(maxSubmissions, kFrameWorkSubmissions)
        << "a bake frame asks for the async compute queue and adds submissions";
    EXPECT_EQ(minSubmissions, kFrameWorkSubmissions) << "the frame's own work did not submit; the check is void";
    Ibl().PublishFinishedBake();
    EXPECT_EQ(Ibl().GetBakeCount(), 1u + kBakes) << "each spread bake must land after its frames, one after another";
}

// The graph keeps kKeptPlanCount compiled plans and reuses one whose declaration equals the frame's. Every frame
// of a spread bake declares one graph, so once one bake has kept it, every frame of a sun that moves each frame
// reuses it and compiles nothing.
TEST_F(SkyEnvironmentBakeTest, ASunThatMovesEachFrameReusesAKeptPlanOnEachFrameOfTheBake)
{
    BakeFirst();
    uint32_t shapes = 0;
    uint32_t compiledOnceWarm = 0;
    constexpr uint32_t kWarmBakes = 1;
    constexpr uint32_t kBakes = 3;
    for (uint32_t i = 0; i < (kWarmBakes + kBakes) * kBakeFrames; ++i)
    {
        SetSun(30.0f + 0.01f * static_cast<float>(i + 1));
        const BakeFrame frame = RunFrame();
        if (frame.ReusedPlan)
            continue;
        if (i < kWarmBakes * kBakeFrames)
            ++shapes;
        else
            ++compiledOnceWarm;
    }
    RecordProperty("BakeDeclarationsCompiledWhileWarming", std::to_string(shapes));
    RecordProperty("FramesCompiledOnceWarm", std::to_string(compiledOnceWarm));
    EXPECT_GT(shapes, 0u) << "the warm bake compiled no plan; the check is void";
    EXPECT_EQ(compiledOnceWarm, 0u)
        << "the bake declares more graphs than the graph keeps, so its frames evict each other's plans";
}

// A kept plan is of the whole frame: one per pair of a sky bake graph and a graph of the other work, which here
// adds a pass on every third frame. After the first interval, the bake compiles no graph over three intervals
// of a sun that moves each frame, then of a sun that moves in steps.
TEST_F(SkyEnvironmentBakeTest, ASpreadBakeCompilesNoGraphAfterItsFirstInterval)
{
    BakeFirst();
    struct Drive
    {
        const char* Name;
        uint32_t SunFrames; // the sun moves once this many frames
    };
    constexpr uint32_t kOtherBakeFrames = 3;
    constexpr uint32_t kCountedIntervals = 3;
    uint32_t sunMoves = 0;
    for (const Drive drive : {Drive{"each frame", 1u}, Drive{"in steps", kSteppedSunFrames}})
    {
        const uint32_t interval = std::max(kBakeFrames, drive.SunFrames);
        uint32_t compiledWhileWarming = 0;
        uint32_t compiledAfter = 0;
        for (uint32_t i = 0; i < (1u + kCountedIntervals) * interval; ++i)
        {
            if (i % drive.SunFrames == 0)
                SetSun(30.0f + 0.01f * static_cast<float>(++sunMoves));
            const BakeFrame frame = RunFrame(i % kOtherBakeFrames == 0);
            (i < interval ? compiledWhileWarming : compiledAfter) += frame.CompiledPlan ? 1u : 0u;
        }
        RecordProperty(std::string("CompiledWhileWarming.") + drive.Name, std::to_string(compiledWhileWarming));
        RecordProperty(std::string("CompiledAfterFirstInterval.") + drive.Name, std::to_string(compiledAfter));
        EXPECT_EQ(compiledAfter, 0u) << "a sun that moves " << drive.Name
                                     << ": the bake declares more graphs than the graph keeps";
    }
    EXPECT_GT(Ibl().GetBakeCount(), 2u) << "the spread bakes did not land; the check is void";
}

// A sun that steps every 12th frame bakes each step, at most one face prefilter a frame, and the cubes reach a
// step within 2 * kSpreadBakeFrames frames. The frame after the last bake declares no bake pass, and the still
// sky bakes no more.
TEST_F(SkyEnvironmentBakeTest, ASunThatMovesInStepsBakesEachStepSpreadOverItsFrames)
{
    BakeFirst();
    constexpr uint32_t kSteps = 8;
    uint64_t stepDigests[kSteps] = {};
    uint32_t stepFrames[kSteps] = {};
    uint32_t reachedAfter[kSteps] = {};
    uint32_t maxPrefilters = 0;
    uint32_t lastBakeFrame = UINT32_MAX; // the frame that publishes the last step
    uint32_t declaredAfterLastBake = UINT32_MAX;
    constexpr uint32_t kFrames = kSteps * kSteppedSunFrames + 2u * kBakeFrames;
    for (uint32_t i = 0; i < kFrames; ++i)
    {
        if (i % kSteppedSunFrames == 0 && i / kSteppedSunFrames < kSteps)
        {
            const uint32_t s = i / kSteppedSunFrames;
            SetSun(30.0f + 0.1f * static_cast<float>(s + 1));
            stepDigests[s] = m_Source->InputDigest();
            stepFrames[s] = i;
        }
        const BakeFrame frame = RunFrame();
        maxPrefilters = std::max(maxPrefilters, frame.FacePrefilters);
        if (lastBakeFrame != UINT32_MAX && i == lastBakeFrame + 1)
            declaredAfterLastBake = frame.Declared;
        if (lastBakeFrame == UINT32_MAX && stepDigests[kSteps - 1] != 0 &&
            Ibl().GetLastBakedDigest() == stepDigests[kSteps - 1])
            lastBakeFrame = i;
        // The cubes reach step s once they hold step s or a later one.
        for (uint32_t held = 0; held < kSteps; ++held)
        {
            if (stepDigests[held] == 0 || stepDigests[held] != Ibl().GetLastBakedDigest())
                continue;
            for (uint32_t s = 0; s <= held; ++s)
                if (reachedAfter[s] == 0)
                    reachedAfter[s] = i + 1 - stepFrames[s];
        }
    }
    uint32_t worstLag = 0;
    for (uint32_t s = 0; s < kSteps; ++s)
    {
        EXPECT_GT(reachedAfter[s], 0u) << "the cubes never reached step " << s;
        EXPECT_LE(reachedAfter[s], 2u * kBakeFrames) << "step " << s << " waited more than two bakes";
        worstLag = std::max(worstLag, reachedAfter[s]);
    }
    RecordProperty("SteppedSunWorstLagFrames", std::to_string(worstLag));
    EXPECT_EQ(Ibl().GetLastBakedDigest(), stepDigests[kSteps - 1]) << "the last bake does not hold the last step";
    EXPECT_EQ(maxPrefilters, 1u) << "a frame prefilters more than one face, or none ever ran";
    ASSERT_NE(declaredAfterLastBake, UINT32_MAX) << "the frame after the last bake did not run; the check is void";
    EXPECT_EQ(declaredAfterLastBake, 0u) << "the frame after the last bake declares bake passes";
    const uint64_t settledBakes = Ibl().GetBakeCount();
    const BakeFrame rest = RunFrame();
    RecordProperty("BarrierBatchesAtRest", std::to_string(rest.BarrierBatches));
    EXPECT_EQ(rest.Declared, 0u) << "a still sky starts a bake again";
    EXPECT_EQ(Ibl().GetBakeCount(), settledBakes) << "a still sky bakes again";
}

// Readers sample the prefilter and irradiance cubes of the last whole bake until the new bake is whole: no frame of
// the bake writes a cube that readers sample, and the next frame publishes both cubes before it emits a draw.
TEST_F(SkyEnvironmentBakeTest, ReadersSampleTheOldCubesUntilTheFrameAfterTheBake)
{
    BakeFirst();
    const FrontCubes old = Cubes();
    SetSun(45.0f);
    bool convolved = false;
    for (uint32_t i = 0; i < kBakeFrames; ++i)
    {
        const BakeFrame frame = RunFrame();
        ASSERT_GT(frame.Passes, 0u) << "frame " << i << " of the bake declared nothing; the check is void";
        EXPECT_FALSE(frame.WritesFrontPrefilter) << "frame " << i << " writes the prefilter cube that readers sample";
        EXPECT_FALSE(frame.WritesIrradiance) << "frame " << i << " writes the irradiance cube that readers sample";
        EXPECT_EQ(Cubes(), old) << "frame " << i << " published a cube before the bake was whole";
        EXPECT_EQ(Ibl().GetBakeCount(), 1u) << "frame " << i << " counts the bake before it is published";
        convolved = convolved || frame.WritesBackIrradiance;
    }
    EXPECT_TRUE(convolved) << "no frame of the bake convolves the irradiance";
    EmitDraws();
    EXPECT_NE(Cubes().Prefilter, old.Prefilter) << "the draws of the next frame bind the old reflections";
    EXPECT_NE(Cubes().Irradiance, old.Irradiance) << "the draws of the next frame bind the old irradiance";
    EXPECT_EQ(Ibl().GetBakeCount(), 2u) << "the publish did not record the bake";
}

// Each editor window declares the bake node, after the app frame's draws were emitted.
TEST_F(SkyEnvironmentBakeTest, ABakeThatEndsInTheFirstOfTwoWindowsWaitsForTheNextDraws)
{
    ExpectTheDrawsOfEachFrameKeepTheirCubes(2);
}

TEST_F(SkyEnvironmentBakeTest, ABakeThatEndsInAnyOfThreeWindowsWaitsForTheNextDraws)
{
    ExpectTheDrawsOfEachFrameKeepTheirCubes(3);
}

// An app frame can build the draw lists twice. The second build finds nothing to publish: it swaps no cube back.
TEST_F(SkyEnvironmentBakeTest, ASecondBuildOfTheDrawListsPublishesNothing)
{
    BakeFirst();
    const FrontCubes old = Cubes();
    SetSun(45.0f);
    for (uint32_t i = 0; i < kBakeFrames; ++i)
        RunFrame();
    EmitDraws();
    const FrontCubes published = Cubes();
    ASSERT_NE(published.Prefilter, old.Prefilter) << "the first build published nothing; the check is void";
    m_Services->BuildWorldBatchKeys();
    EXPECT_EQ(Cubes(), published) << "the second build swapped the old cubes back in";
    EXPECT_EQ(Ibl().GetBakeCount(), 2u) << "the second build recorded the bake again";
}

// A frame without the IBLGen node declares no bake step. It publishes a whole bake with both cubes, and it publishes
// nothing of a bake that still has steps to run.
TEST_F(SkyEnvironmentBakeTest, AFrameWithoutTheBakeNodePublishesBothCubesOrNone)
{
    BakeFirst();
    const FrontCubes old = Cubes();
    SetSun(45.0f);
    for (uint32_t i = 0; i < kBakeFrames; ++i)
    {
        EmitDraws();
        EXPECT_EQ(Cubes(), old) << "a frame without the node published a bake with " << i << " steps";
        RunFrame();
    }
    EmitDraws();
    EXPECT_NE(Cubes().Prefilter, old.Prefilter) << "the whole bake waits for the node";
    EXPECT_NE(Cubes().Irradiance, old.Irradiance) << "new reflections show with the old irradiance";
}

// A scene load: the sky goes, and another sky comes while a bake runs. The first frame of the first scene writes the
// cubes that its draws bind. After the load, the readers get the back cubes only when the new sky's own bake wrote
// all six prefilter faces and the irradiance.
TEST_F(SkyEnvironmentBakeTest, TheFirstPublishAfterASceneLoadShowsOnlyCubesThatItsBakeWrote)
{
    SetSun(30.0f);
    EmitDraws();
    const FrontCubes bound = Cubes();
    const BakeFrame first = RunFrame();
    EXPECT_TRUE(first.WritesFrontPrefilter && first.WritesIrradiance)
        << "the first frame's draws bind a cube that the frame does not write";
    EXPECT_EQ(Cubes(), bound) << "the first frame swapped in a back cube that no bake wrote";

    SetSun(45.0f);
    constexpr uint32_t kStepsBeforeTheLoad = 3;
    for (uint32_t i = 0; i < kStepsBeforeTheLoad; ++i)
        RunFrame();
    m_Services->GetFeature<SkyRenderFeature>()->ClearActiveSettings();
    EmitDraws();
    RunFrame();
    EXPECT_EQ(Cubes(), bound) << "a frame without a sky published a part of a bake";

    SetSun(60.0f);
    uint32_t faces = 0;
    bool irradiance = false;
    for (uint32_t i = 0; i < kBakeFrames; ++i)
    {
        EmitDraws();
        ASSERT_EQ(Cubes(), bound) << "published after " << faces << " of six faces, irradiance " << irradiance;
        const BakeFrame frame = RunFrame();
        faces += frame.FacePrefilters;
        irradiance = irradiance || frame.WritesBackIrradiance;
    }
    EXPECT_EQ(faces, ImageBasedLightingFeature::kNumCaptureFaces) << "the bake after the load skipped a face";
    EXPECT_TRUE(irradiance) << "the bake after the load convolved no irradiance";
    EmitDraws();
    EXPECT_NE(Cubes().Prefilter, bound.Prefilter) << "the bake after the load was not published; the check is void";
    EXPECT_NE(Cubes().Irradiance, bound.Irradiance);
}

// A frame that is declared and not executed leaves its step of the bake undone. The publish of that bake swaps no
// cube and records no bake, the light meter gets no copy of it, and the sky bakes again over the next interval.
TEST_F(SkyEnvironmentBakeTest, ABakeWithAStepThatDidNotExecutePublishesNothingAndBakesAgain)
{
    m_Services->EnsureFeature<IrradianceReadbackFeature>();
    BakeFirst();
    const TextureHandle oldPrefilter = Ibl().GetPrefilterCube();
    const uint64_t bakesBefore = Ibl().GetBakeCount();
    SetSun(45.0f);
    const BakeFrame capture = RunFrame();
    ASSERT_GT(capture.FaceCaptures, 0u) << "the bake did not start with its captures; the check is void";
    DeclareFrame(/*otherBake=*/false); // the step that prefilters the first face, not executed
    uint32_t meterCopies = 0;
    for (uint32_t i = 2; i < kBakeFrames; ++i)
        meterCopies += RunFrame().MeterCopies;
    EXPECT_EQ(meterCopies, 0u) << "the light meter copies the irradiance of a bake that is not published";
    Ibl().PublishFinishedBake();
    EXPECT_EQ(Ibl().GetPrefilterCube().id, oldPrefilter.id) << "the publish swapped in a partly prefiltered cube";
    EXPECT_EQ(Ibl().GetBakeCount(), bakesBefore) << "the publish recorded a bake with a step that did not run";

    for (uint32_t i = 0; i < kBakeFrames; ++i)
        meterCopies += RunFrame().MeterCopies;
    EXPECT_EQ(meterCopies, 1u) << "the light meter does not copy the irradiance of the whole bake once";
    Ibl().PublishFinishedBake();
    EXPECT_NE(Ibl().GetPrefilterCube().id, oldPrefilter.id) << "the next bake did not swap the prefilter cubes";
    EXPECT_EQ(Ibl().GetBakeCount(), bakesBefore + 1u) << "the sky did not bake again over the next interval";
    EXPECT_EQ(Ibl().GetLastBakedDigest(), m_Source->InputDigest()) << "the next bake does not hold the sky";
}

// A pass without a pipeline executes and dispatches nothing, so its back cube keeps older texels. The publish of that
// bake swaps no cube. The sky bakes again, and that bake is published when the pipeline is back.
TEST_F(SkyEnvironmentBakeTest, ABakeWithAPassThatDispatchedNothingPublishesNothing)
{
    BakeFirst();
    float sun = 45.0f;
    for (const auto& step : SkyEnvironmentSourceTestAccess::kComputeSteps)
    {
        SCOPED_TRACE(step.Name);
        const FrontCubes old = Cubes();
        SetSun(sun += 5.0f);
        const ComputePipelineId pipeline = std::exchange(m_Source->*step.Pipeline, {});
        ASSERT_TRUE(pipeline.IsValid());
        for (uint32_t i = 0; i < kBakeFrames; ++i)
            RunFrame();
        Ibl().PublishFinishedBake();
        EXPECT_EQ(Cubes(), old) << "a cube that the bake did not write whole was published";

        m_Source->*step.Pipeline = pipeline;
        for (uint32_t i = 0; i < kBakeFrames; ++i)
            RunFrame();
        Ibl().PublishFinishedBake();
        EXPECT_NE(Cubes().Prefilter, old.Prefilter) << "the sky did not bake again";
        EXPECT_NE(Cubes().Irradiance, old.Irradiance) << "the sky did not bake again";
    }
}

// After warm-up the bake of a moving sun requests no memory, on any thread, in any frame of its interval.
TEST_F(SkyEnvironmentBakeTest, AWarmBakeOfAMovingSunRequestsNoMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    BakeFirst();
    // Warm the front and back cubes and every frame slot that runs each bake step. With eight steps
    // and three Vulkan slots, the third bake first uses one slot for mip downsampling.
    const uint32_t warmBakes = std::max(2u, m_Device->GetFramesInFlight());
    const uint64_t firstBake = Ibl().GetBakeCount();
    uint32_t frameIndex = 0;
    for (; frameIndex < warmBakes * kBakeFrames; ++frameIndex)
    {
        SetSun(30.0f + 0.01f * static_cast<float>(frameIndex + 1));
        RunFrame();
    }
    const uint64_t bakesBefore = Ibl().GetBakeCount();
    ASSERT_EQ(bakesBefore, firstBake + warmBakes - 1u) << "the warm-up did not publish every bake but the last";
    uint64_t frameRequests[kBakeFrames] = {};
    for (uint32_t i = 0; i < kBakeFrames; ++i, ++frameIndex)
    {
        SetSun(30.0f + 0.01f * static_cast<float>(frameIndex + 1));
        Memory::AllocationCountScope scope(Memory::CountWindow::Process);
        RunFrame();
        frameRequests[i] = scope.Count();
    }
    ASSERT_EQ(Ibl().GetBakeCount(), bakesBefore + 1u) << "no whole bake ran in the window; the check is void";
    for (uint32_t i = 0; i < kBakeFrames; ++i)
        EXPECT_EQ(frameRequests[i], 0u) << "frame " << i << " of a warm bake interval requests memory";
}
