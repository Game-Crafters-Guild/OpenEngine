// In each phase of a warm frame of a small scene, the frame thread's fewest operator new calls over the
// counted frames equal the phase's known count (0 on macOS Metal); more or fewer fails. The count
// excludes other threads and, on macOS, excludes external libraries such as the Metal driver.

// Skips when no window or render device can be created, or on a platform whose warm frame is not measured.

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Engine/Hosting/RuntimeHost.h"
#include "Engine/Rendering/FrameOrchestrator.h"
#include "Engine/Rendering/PackageShaderDirs.h"
#include "Engine/Rendering/RenderDeviceContext.h"
#include "Memory/AllocationCountScope.h"
#include "Platform/Window.h"
#include "Rendering/Core/Device.h"
#include "RuntimeHostTestBringUp.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "ScopedPlatformCacheRoot.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <gtest/gtest.h>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{
constexpr float kRenderDeltaTime = 1.0f / 60.0f;
// The longest wait for the scene to be ready to show: the cube bound and its material compiled.
constexpr std::chrono::seconds kMostTimeToReady{120};
// Frames after the scene is ready to show before the count starts. On macOS each phase is at its floor
// within a few frames of the first ready frame.
constexpr int kWarmFrames = 120;
// Frames counted. A phase asks for more on a few frames in a row (at most 14 in the macOS traces), so
// each phase reads its fewest requests over these frames.
constexpr int kCountedFrames = 60;
// The folders under the adapter shader root that every material compile reads.
constexpr std::array<std::string_view, 2> kMaterialShaderFolders = {"Adapters", "Surfaces"};
// The failure message when RunOneFrame returns FrameRun::NotFinished.
constexpr std::string_view kFrameDidNotFinish =
    "a rendered frame did not reach the end of each phase, or the application asked to exit";

// What RunOneFrame did with one frame.
enum class FrameRun : uint8_t
{
    // The host rendered the frame and each phase ended: the counts hold the frame's requests.
    Counted,
    // The host skipped the frame's render: the counts are not written.
    Skipped,
    // A rendered frame did not reach the end of each phase, or the application asked to exit.
    NotFinished,
};

// The phases of one frame, in the order the frame runs them. Each phase ends at a call that the test's
// application or the host's composite hook receives, so the count does not change the frame.
enum class FramePhase : uint8_t
{
    // Platform::Window::PollEvents: the window system's event pump.
    Events,
    // Application::Tick up to the application's Update: the frame timing, the profiler frame, the frame
    // memory and the input.
    FrameStart,
    // From the application's Update to its Render: EngineCore::Update, which runs the asset manager, the
    // world's commands and the rendering loop's systems.
    EngineUpdate,
    // RuntimeHost::Render up to the composite hook: the device frame, the view, the pipeline's frame
    // graph, the finalize and the HUD.
    RenderDeclare,
    // From the composite hook to the end of RuntimeHost::Render: the terminal encode, the render graph's
    // execute and submit, and the present.
    RenderExecute,
    // From the end of the render to the end of Application::Tick: the profiler's frame end and the frame
    // cap.
    FrameEnd,
};
constexpr size_t kPhaseCount = static_cast<size_t>(FramePhase::FrameEnd) + 1;
constexpr std::array<std::string_view, kPhaseCount> kPhaseNames = {
    "events", "frameStart", "engineUpdate", "renderDeclare", "renderExecute", "frameEnd"};

using PhaseCounts = std::array<int64_t, kPhaseCount>;

#if defined(__APPLE__)
constexpr bool kThisPlatformMeasured = true;
constexpr std::string_view kThisPlatformMeasuredOn =
    "Metal: every warm-frame phase measured at 0 on macOS arm64 in DebugFast";
#else
constexpr bool kThisPlatformMeasured = false;
constexpr std::string_view kThisPlatformMeasuredOn = "not measured";
#endif

// The known requests of each phase on this platform, or no value when this platform is not measured.
std::optional<PhaseCounts> SumKnownRequestsOnThisPlatform()
{
    if constexpr (!kThisPlatformMeasured)
        return std::nullopt;
    else
        return PhaseCounts{};
}

// For each phase whose measured requests differ from the known count: the difference and the fix.
// Empty when every phase matches.
std::string CompareWithTheKnownRequests(const PhaseCounts& measured, const PhaseCounts& known)
{
    std::string verdict;
    for (size_t phase = 0; phase < kPhaseCount; ++phase)
    {
        const int64_t difference = measured[phase] - known[phase];
        if (difference == 0)
            continue;
        verdict += "The " + std::string(kPhaseNames[phase]) + " phase asks for " + std::to_string(measured[phase]) +
                   " requests a frame and the known count is " + std::to_string(known[phase]) + ". ";
        verdict += "Remove the requests that the change added (" + std::to_string(difference) +
                   " a frame): to find them, break on Memory::Detail::OnAllocation in a counted frame.\n";
    }
    if (!verdict.empty())
        verdict += "The known counts were measured on " + std::string(kThisPlatformMeasuredOn) +
                   ". On another machine or in another configuration, a difference can come from the machine "
                   "and not from the change.\n";
    return verdict;
}

// A unit cube with one quad per face.
constexpr const char* kCubeObj = R"(v -0.5 -0.5 -0.5
v 0.5 -0.5 -0.5
v 0.5 0.5 -0.5
v -0.5 0.5 -0.5
v -0.5 -0.5 0.5
v 0.5 -0.5 0.5
v 0.5 0.5 0.5
v -0.5 0.5 0.5
f 1 4 3 2
f 5 6 7 8
f 1 2 6 5
f 4 8 7 3
f 1 5 8 4
f 2 3 7 6
)";

// The application of the frame: it renders the host's frame and ends each phase of the frame's count.
class CountedFrameApplication final : public Application
{
public:
    using Application::Application;

    void SetHost(RuntimeHost& host) { m_Host = &host; }
    // Once called, each render asks for one request more, which the render execute phase includes.
    void PlantARequestInEachRender() { m_PlantRequest = true; }

    // Runs one frame as the platform loop does: the event pump, then Tick. When the host rendered the
    // frame, writes each phase's requests on this thread to `counts`.
    FrameRun RunOneFrame(PhaseCounts& counts)
    {
        const Memory::AllocationCountScope frame(Memory::CountWindow::ThisThread);
        m_Frame = &frame;
        m_PhaseEnds.fill(kNotReached);
        m_LastRender.reset();
        Platform::Window::PollEvents();
        EndPhase(FramePhase::Events);
        const bool ticked = Tick();
        EndPhase(FramePhase::FrameEnd);
        m_Frame = nullptr;
        if (!ticked || !m_LastRender)
            return FrameRun::NotFinished;
        if (*m_LastRender != RuntimeFrameResult::Rendered)
            return FrameRun::Skipped;
        uint64_t phaseStart = 0;
        for (size_t phase = 0; phase < kPhaseCount; ++phase)
        {
            if (m_PhaseEnds[phase] == kNotReached)
                return FrameRun::NotFinished;
            counts[phase] = static_cast<int64_t>(m_PhaseEnds[phase] - phaseStart);
            phaseStart = m_PhaseEnds[phase];
        }
        return FrameRun::Counted;
    }

    // What the host did with the render of the last frame that RunOneFrame ran. Valid after FrameRun::Skipped.
    RuntimeFrameResult GetLastRenderResult() const { return *m_LastRender; }

    // The host's composite hook calls it.
    void EndRenderDeclare() { EndPhase(FramePhase::RenderDeclare); }

protected:
    void Update(float64) override { EndPhase(FramePhase::FrameStart); }

    void Render() override
    {
        EndPhase(FramePhase::EngineUpdate);
        m_LastRender = m_Host->Render(kRenderDeltaTime);
        if (m_PlantRequest)
            m_Planted = std::make_unique<uint64_t>(m_PhaseEnds[static_cast<size_t>(FramePhase::RenderDeclare)]);
        EndPhase(FramePhase::RenderExecute);
    }

private:
    static constexpr uint64_t kNotReached = std::numeric_limits<uint64_t>::max();

    // Ends `phase` at the frame count's reading now.
    void EndPhase(FramePhase phase)
    {
        if (m_Frame)
            m_PhaseEnds[static_cast<size_t>(phase)] = m_Frame->Count();
    }

    RuntimeHost* m_Host = nullptr;
    // What the host did with this frame's render; empty until the frame's Render runs.
    std::optional<RuntimeFrameResult> m_LastRender;
    bool m_PlantRequest = false;
    std::unique_ptr<uint64_t> m_Planted;
    const Memory::AllocationCountScope* m_Frame = nullptr;
    std::array<uint64_t, kPhaseCount> m_PhaseEnds{};
};

// Brings up the engine and the runtime host over a project with the forward pipeline and a cube model.
// TearDown releases everything whether or not the test body returned early.
class SteadyFrame : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_PreviousCwd = fs::current_path();
        const fs::path& root = m_Root.emplace(TestUtils::MakeUniqueTempDirectory("steady-frame")).Path();
        // The device persists its pipeline cache, so the cache root lives under the test's root.
        m_CacheRoot.emplace(root / "cache-root");
        Testing::WriteTextFile(root / "Assets/Models/Cube.obj", kCubeObj);
        const fs::path pipeline = TestPaths::StagedEngineAssetsDir() / "RenderPipelines/ForwardPlus.rendergraph";
        ASSERT_TRUE(fs::is_regular_file(pipeline)) << pipeline << " is not staged: build the StageTestAssets target";
        fs::create_directories(root / "Assets/RenderPipelines");
        fs::copy_file(pipeline, root / "Assets/RenderPipelines/ForwardPlus.rendergraph");

        m_Application =
            std::make_unique<CountedFrameApplication>(Testing::ConfigureRuntimeHostTestEngine("SteadyFrameTest", root));

        RuntimeHostDesc desc =
            Testing::MakeRuntimeHostTestDesc("SteadyFrameTest", "RenderPipelines/ForwardPlus.rendergraph");
        // The composite hook ends the render's declare phase. The Player sets this hook on every frame too.
        RuntimeHostHooks hooks;
        CountedFrameApplication* application = m_Application.get();
        hooks.OnFrameComposited = [application](RuntimeFrameReadback&) { application->EndRenderDeclare(); };
        m_Host = std::make_unique<RuntimeHost>(*m_Application, desc, std::move(hooks));
        m_Application->SetHost(*m_Host);
        ASSERT_TRUE(m_Application->Initialize());
        ASSERT_NO_FATAL_FAILURE(Testing::UseTheStagedRuntimeAssets());
        Testing::BringUpWindowAndDevice(*m_Host);
    }

    void TearDown() override
    {
        if (m_Host)
            m_Host->Shutdown();
        m_Host.reset();
        if (m_Application)
            m_Application->Shutdown();
        m_Application.reset();
        m_CacheRoot.reset();
        std::error_code ec;
        fs::current_path(m_PreviousCwd, ec);
        m_Root.reset();
    }

    // The known requests of each phase on this platform (0 on macOS Metal), or no value with the reason the test skips.
    std::optional<PhaseCounts> GetKnownRequestsForThisDevice(std::string& reason) const
    {
#if defined(__APPLE__)
        if (m_Host->GetRenderDeviceContext()->GetDevice()->GetAPI() != Rendering::GraphicsAPI::Metal)
        {
            reason = "the macOS counts are measured on Metal, and GE_GFX_API selects another API";
            return std::nullopt;
        }
#endif
        std::optional<PhaseCounts> known = SumKnownRequestsOnThisPlatform();
        if (!known)
            reason = "this platform's warm frame is not measured yet: run this test on it, and set kThisPlatformMeasured "
                     "when every phase reads 0";
        return known;
    }

    // Loads the pipeline and puts the scene in the primary world: the default camera, a directional
    // light that casts shadows and the cube in front of the camera.
    void BuildTheScene()
    {
        ASSERT_EQ(m_Host->LoadRenderPipeline(), Engine::Renderer::PipelineResolveFailure::None);
        ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
        ASSERT_NE(world, nullptr);
        m_Host->EnsureCamera(*world);

        Components::Light sun{};
        sun.CastsShadows = true;
        world->Create(sun, Components::Transform{});

        const GUID cube = EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid("Models/Cube.obj");
        ASSERT_FALSE(cube.IsNull()) << "the project's cube model is not in the asset registry";
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(cube);
        m_Cube = world->Create(renderer, Components::Transform{}).GetHandle();
    }

    // True when the cube is bound and the engine's load tracker holds no work of the scene's first frame.
    bool IsTheSceneReadyToShow() const
    {
        ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
        const auto* renderer = world->GetComponent<Components::MeshRenderer>(m_Cube);
        return renderer && renderer->meshGpuHandleId != 0 &&
               EngineCore::GetInstance().GetSceneLoadTracker().IsReadyToShow();
    }

    // Runs frames until the host renders one, and writes that frame's requests to `counts`. Fails when a rendered
    // frame does not finish, or after Testing::kMostSkippedFramesInARow skipped frames in a row.
    ::testing::AssertionResult RunOneRenderedFrame(PhaseCounts& counts)
    {
        for (int frame = 0; frame < Testing::kMostSkippedFramesInARow; ++frame)
        {
            switch (m_Application->RunOneFrame(counts))
            {
            case FrameRun::Counted: return ::testing::AssertionSuccess();
            case FrameRun::NotFinished: return ::testing::AssertionFailure() << kFrameDidNotFinish;
            case FrameRun::Skipped: break;
            }
        }
        return ::testing::AssertionFailure() << Testing::DescribeSkippedFrames(m_Application->GetLastRenderResult());
    }

    // Renders until the scene is ready to show, then the warm frames, then the counted frames. Writes
    // each phase's fewest requests over the counted frames to `fewest`.
    void MeasureTheWarmFrame(PhaseCounts& fewest)
    {
        ASSERT_NO_FATAL_FAILURE(BuildTheScene());
        PhaseCounts counts{};
        int framesToReady = 0;
        const auto deadline = std::chrono::steady_clock::now() + kMostTimeToReady;
        for (; !IsTheSceneReadyToShow(); ++framesToReady)
        {
            ASSERT_TRUE(std::chrono::steady_clock::now() < deadline)
                << "the scene is not ready to show: " << EngineCore::GetInstance().GetSceneLoadTracker().Describe();
            ASSERT_TRUE(RunOneRenderedFrame(counts));
        }
        RecordProperty("framesToReady", framesToReady);
        for (int frame = 0; frame < kWarmFrames; ++frame)
            ASSERT_TRUE(RunOneRenderedFrame(counts));
        // Without the material shader folders no material compiles, so the frame does less work than the
        // game's frame.
        const fs::path adapterShaders = ResolveAdapterShaderDir(EngineCore::GetInstance().GetAssetManager());
        for (std::string_view folder : kMaterialShaderFolders)
            ASSERT_TRUE(fs::is_directory(adapterShaders / folder))
                << "the material shaders are not staged: " << (adapterShaders / folder)
                << " is not a folder; build the StageTestAssets target, which stages it";

        fewest.fill(std::numeric_limits<int64_t>::max());
        for (int frame = 0; frame < kCountedFrames; ++frame)
        {
            ASSERT_TRUE(RunOneRenderedFrame(counts));
            for (size_t phase = 0; phase < kPhaseCount; ++phase)
                fewest[phase] = std::min(fewest[phase], counts[phase]);
        }
        for (size_t phase = 0; phase < kPhaseCount; ++phase)
            RecordProperty(std::string(kPhaseNames[phase]) + "Requests", std::to_string(fewest[phase]));
    }

    fs::path m_PreviousCwd;
    std::optional<TestUtils::ScopedTempDir> m_Root;
    std::optional<TestUtils::ScopedPlatformCacheRoot> m_CacheRoot;
    std::unique_ptr<CountedFrameApplication> m_Application;
    std::unique_ptr<RuntimeHost> m_Host;
    ECS::EntityHandle m_Cube{};
};
} // namespace

TEST_F(SteadyFrame, AWarmFrameAsksOnlyForItsKnownRequests)
{
    PhaseCounts measured{};
    ASSERT_NO_FATAL_FAILURE(MeasureTheWarmFrame(measured));
    std::string reason;
    const std::optional<PhaseCounts> known = GetKnownRequestsForThisDevice(reason);
    if (!known)
        GTEST_SKIP() << reason;
    const std::string verdict = CompareWithTheKnownRequests(measured, *known);
    EXPECT_TRUE(verdict.empty()) << verdict;
}

// The pass case's twin: one request more in each render shows as one request more than the known count.
TEST_F(SteadyFrame, ARequestPlantedInEachRenderIsOneMoreThanTheKnownRequests)
{
    m_Application->PlantARequestInEachRender();
    PhaseCounts measured{};
    ASSERT_NO_FATAL_FAILURE(MeasureTheWarmFrame(measured));
    std::string reason;
    const std::optional<PhaseCounts> known = GetKnownRequestsForThisDevice(reason);
    if (!known)
        GTEST_SKIP() << reason;
    const size_t render = static_cast<size_t>(FramePhase::RenderExecute);
    EXPECT_EQ(measured[render], (*known)[render] + 1);
    EXPECT_NE(CompareWithTheKnownRequests(measured, *known).find("The renderExecute phase asks for"),
              std::string::npos);
}
