// In each phase of a warm frame of a small scene, the frame thread's fewest operator new calls over the
// counted frames equal the sum of the phase's rows in kKnownRequests; more or fewer fails. The count
// includes the graphics driver's calls on the frame thread and no call of another thread.

// Skips when no window or render device can be created, on a platform whose column is not measured,
// and on a Mac and configuration whose Metal driver requests are not in kMetalDriverRequests.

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

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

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

constexpr std::optional<uint32_t> kNotMeasured = std::nullopt;
constexpr std::string_view kNoPullRequestYet = "no pull request yet";

// Where a row's macOS value comes from.
enum class MacOSValue : uint8_t
{
    // The row's MacOSMetal field.
    FromTheRow,
    // The kMetalDriverRequests row of this machine and configuration.
    FromThisMachinesDriver,
};

// One known cause of requests in a warm frame: its phase, its requests a frame on each platform, the
// asking functions (or the phase's functions when no instrument named them) and the change that removes
// them.
struct KnownRequest
{
    FramePhase Phase;
    std::optional<uint32_t> MacOSMetal;
    std::optional<uint32_t> Windows;
    std::optional<uint32_t> Linux;
    std::string_view Cause;
    std::string_view RemovedBy;
    MacOSValue MacOSSource = MacOSValue::FromTheRow;
};

// The known requests of a warm frame. A change that removes requests lowers the row of their cause by
// the number it removes; a row at zero is deleted. A platform's column is filled from a run on that
// platform, never estimated.
constexpr KnownRequest kKnownRequests[] = {
    {FramePhase::EngineUpdate, 2, kNotMeasured, kNotMeasured,
     "RenderingLoop::Update, the rendering loop's systems on the frame thread, which EngineCore::Update calls; "
     "cause not named. 2 fewer than 16 since main from fe5f090381 to 760e6419ec; cause not named. 2 fewer than "
     "14 since TerrainExtractionSystem refills its TerrainRenderedViews in place (TerrainRenderedViews::Collect "
     "allocated its eye, view id and page camera lists each frame). 2 fewer than 12 since the project material "
     "prewarm reads its roots without a copy (MaterialSystem::PumpProjectPrewarm copied the workspace root and "
     "the asset root each frame). 1 fewer than 10 since PrimitiveGenerator::PlaneSpriteUvGuid derives its GUID "
     "once (ParticleExtraction::Extract asks for it each frame). 1 fewer than 9 since "
     "PostProcessEffectRegistry::ForEach walks a kept list of the registrations (it copied them into a new "
     "vector on each call, and RenderExtractionSystem::ExtractPostProcessVolumes calls it each frame). 6 fewer "
     "than 8 since RenderExtractionSystem::ExtractPostProcessVolumes reads the registry's descriptors in place "
     "(it grew a local list of the effect hooks each frame)",
     kNoPullRequestYet},
    // The renderExecute rows run from RuntimeHostHooks::OnFrameComposited to the end of RuntimeHost::Render:
    // the terminal encode, RGFrame::Execute's record and submit, and the device's Present.
    {FramePhase::RenderExecute, 15, kNotMeasured, kNotMeasured,
     "MetalIndirectCountEncoder, the Metal back end's indirect-count draws: EncodeTranslation 7, EncodeDraw 4, "
     "EndRenderEncoder 4. 2 fewer than 17 since its completion handler is a block "
     "(MetalIndirectCountEncoder::FinishCommandBuffer)",
     kNoPullRequestYet},
    {FramePhase::RenderExecute, 4, kNotMeasured, kNotMeasured,
     "MetalCommandList::CopyBuffer 2 (RenderPipelineInstance::DeclareBufferCarry) and MetalCommandList::FillBuffer "
     "2 (AutoExposureNode::DeclareHistogramPass)",
     kNoPullRequestYet},
    {FramePhase::RenderExecute, kNotMeasured, kNotMeasured, kNotMeasured,
     "the Metal driver's own requests inside the engine's calls to begin a command buffer or an encoder, bind a "
     "descriptor set, fill a buffer, submit and present (this machine's kMetalDriverRequests row)",
     "not the engine's: its count follows the driver and the engine's call count", MacOSValue::FromThisMachinesDriver},
};

#if defined(__APPLE__)
// The configurations that a kMetalDriverRequests row holds for. The test tells them apart by
// GE_DEBUG_INSTRUMENTATION: Debug reads the DebugFast rows, RelWithDebInfo and MinSizeRel the Release rows.
enum class BuildConfiguration : uint8_t
{
    DebugFast,
    Release,
};
constexpr size_t kBuildConfigurationCount = static_cast<size_t>(BuildConfiguration::Release) + 1;
constexpr std::array<std::string_view, kBuildConfigurationCount> kBuildConfigurationNames = {"DebugFast", "Release"};
constexpr BuildConfiguration kThisBuildConfiguration =
    GE_DEBUG_INSTRUMENTATION ? BuildConfiguration::DebugFast : BuildConfiguration::Release;

// The Metal driver's requests in a warm frame's renderExecute on one machine in one configuration. The
// driver's C++ operator new resolves to the test executable's allocation hook, so its requests on the frame
// thread count. Their number changes with the GPU's driver and the macOS version, with no change to the engine.
struct MetalDriverRequests
{
    std::string_view Chip;
    std::string_view MacOSMajor;
    BuildConfiguration Configuration;
    uint32_t Requests;
};

constexpr MetalDriverRequests kMetalDriverRequests[] = {
    // A backtrace of each request of two counted frames, macOS 26.5.2.
    {"Apple M4 Max", "26", BuildConfiguration::DebugFast, 45},
    // The renderExecute count of 20 runs less the phase's engine rows, macOS 27.2.1.
    {"Apple M5 Pro", "27", BuildConfiguration::DebugFast, 41},
    {"Apple M5 Pro", "27", BuildConfiguration::Release, 41},
};

// The graphics API, the machines and the configurations that measured the macOS column.
constexpr std::string_view kThisPlatformsColumnMeasuredOn =
    "Metal: the engineUpdate row measured on an Apple M5 Pro with macOS 27.2.1 in DebugFast and in Release, the "
    "renderDeclare row measured at 9 on an Apple M4 Max with macOS 26.5.2 in DebugFast (it read 67 earlier on the "
    "Apple M5 Pro in DebugFast and in Release), and the "
    "renderExecute engine rows traced on an Apple M4 Max with macOS 26.5.2 in DebugFast";

// A sysctl string value, or an empty string when the name is missing.
std::string ReadSystemString(const char* name)
{
    std::array<char, 256> value{};
    size_t size = value.size();
    if (sysctlbyname(name, value.data(), &size, nullptr, 0) != 0)
        return {};
    return std::string(value.data());
}

// The chip and macOS version of this machine, as kMetalDriverRequests and the failure text name them.
struct ThisMachine
{
    std::string Chip = ReadSystemString("machdep.cpu.brand_string");
    std::string MacOSVersion = ReadSystemString("kern.osproductversion");
};

// The Metal driver's requests on this machine in this build's configuration, or no value when no run on
// this chip, macOS major version and configuration measured them.
std::optional<uint32_t> GetThisMachinesMetalDriverRequests()
{
    static const ThisMachine machine;
    const std::string_view version = machine.MacOSVersion;
    const std::string_view major = version.substr(0, version.find('.'));
    for (const MetalDriverRequests& row : kMetalDriverRequests)
        if (row.Chip == machine.Chip && row.MacOSMajor == major && row.Configuration == kThisBuildConfiguration)
            return row.Requests;
    return std::nullopt;
}
#else
constexpr std::string_view kThisPlatformsColumnMeasuredOn = "not measured";
#endif

// This platform's column of a row: the known requests of the frame on this platform.
std::optional<uint32_t> GetThisPlatformsColumn(const KnownRequest& row)
{
#if defined(__APPLE__)
    return row.MacOSSource == MacOSValue::FromThisMachinesDriver ? GetThisMachinesMetalDriverRequests()
                                                                  : row.MacOSMetal;
#elif defined(_WIN32)
    return row.Windows;
#else
    return row.Linux;
#endif
}

// The sum of this platform's column for each phase, or no value when a row of the column is not measured.
std::optional<PhaseCounts> SumKnownRequestsOnThisPlatform()
{
    PhaseCounts known{};
    for (const KnownRequest& row : kKnownRequests)
    {
        const std::optional<uint32_t> requests = GetThisPlatformsColumn(row);
        if (!requests)
            return std::nullopt;
        known[static_cast<size_t>(row.Phase)] += *requests;
    }
    return known;
}

// For each phase whose measured requests differ from the known list: the difference, the fix and the
// phase's known rows. Empty when every phase equals its rows.
std::string CompareWithTheKnownRequests(const PhaseCounts& measured, const PhaseCounts& known)
{
    std::string verdict;
    for (size_t phase = 0; phase < kPhaseCount; ++phase)
    {
        const int64_t difference = measured[phase] - known[phase];
        if (difference == 0)
            continue;
        verdict += "The " + std::string(kPhaseNames[phase]) + " phase asks for " + std::to_string(measured[phase]) +
                   " requests a frame and the known list has " + std::to_string(known[phase]) + ". ";
        if (difference > 0)
            verdict += "Remove the requests that the change added (" + std::to_string(difference) +
                       " a frame): to find them, break on Memory::Detail::OnAllocation in a counted frame.\n";
        else
            verdict += "Lower the row of the cause that the change removed by " + std::to_string(-difference) +
                       " in kKnownRequests, in the same change. When the change removed no request on purpose, the "
                       "frame does less work than before: find what stopped drawing.\n";
        verdict += "The known rows of the phase:\n";
        for (const KnownRequest& row : kKnownRequests)
            if (static_cast<size_t>(row.Phase) == phase)
                verdict += "  " + std::to_string(GetThisPlatformsColumn(row).value_or(0)) + ": " +
                           std::string(row.Cause) + " (removed by: " + std::string(row.RemovedBy) + ")\n";
    }
    if (!verdict.empty())
        verdict += "This platform's column was measured on " + std::string(kThisPlatformsColumnMeasuredOn) +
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

    // The known list's sums on this platform, or no value with the reason the test skips.
    std::optional<PhaseCounts> GetKnownRequestsForThisDevice(std::string& reason) const
    {
#if defined(__APPLE__)
        if (m_Host->GetRenderDeviceContext()->GetDevice()->GetAPI() != Rendering::GraphicsAPI::Metal)
        {
            reason = "the macOS column of the known list is measured on Metal, and GE_GFX_API selects another API";
            return std::nullopt;
        }
        const ThisMachine machine;
        const std::string configuration(kBuildConfigurationNames[static_cast<size_t>(kThisBuildConfiguration)]);
        RecordProperty("machine", machine.Chip + ", macOS " + machine.MacOSVersion);
        RecordProperty("configuration", configuration);
        if (!GetThisMachinesMetalDriverRequests())
        {
            reason = "the Metal driver's requests are not measured on " + machine.Chip + " with macOS " +
                     machine.MacOSVersion + " in " + configuration + ": run this test there in " + configuration +
                     " and add a kMetalDriverRequests row with the renderExecute count of its XML record less the "
                     "phase's engine rows";
            return std::nullopt;
        }
#endif
        std::optional<PhaseCounts> known = SumKnownRequestsOnThisPlatform();
        if (!known)
            reason = "the known list has no column for this platform yet: run this test, read the counts in its XML "
                     "record and fill the column";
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

// The pass case's twin: one request more in each render shows as one request more than the known list.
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
