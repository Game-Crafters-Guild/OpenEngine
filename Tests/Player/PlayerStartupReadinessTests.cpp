// The Player's startup load, the tick at which its startup scene arrives, and when the scene is ready for
// its startup line and its --screenshot capture: after the reveal, when the spline recipes are settled.

#include "PlayerStartupReadiness.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Components/Name.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/Query.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Hosting/RuntimeHost.h"
#include "Engine/Loading/SceneLoadInstantiated.h"
#include "Engine/Loading/SceneLoadRequest.h"
#include "Engine/Loading/SceneLoader.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "Scripting/ScriptsConfig.h"
#include "TestUserSystem.h"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>

#include <gtest/gtest.h>

namespace GameEngine
{
namespace
{
namespace fs = std::filesystem;

constexpr float64 kFrameSeconds = 1.0 / 60.0;
constexpr int kFrameCap = 600;
// A part of a step: a float frame delta is a little short of or over its whole steps.
constexpr float64 kStepPartTolerance = 1.0e-4;
constexpr std::string_view kSceneEntity = "Startup gate";

TEST(PlayerStartupReadiness, TheSceneIsReadyWhenItIsRevealedAndTheRecipesAreSettled)
{
    PlayerStartupReadiness readiness;
    readiness.Begin();

    EXPECT_FALSE(readiness.Update(/*sceneLoadsEnded=*/false, /*recipesSettled=*/true, kFrameSeconds));
    EXPECT_FALSE(readiness.Update(true, false, kFrameSeconds));
    EXPECT_TRUE(readiness.IsPending());
    EXPECT_TRUE(readiness.Update(true, true, kFrameSeconds));

    EXPECT_FALSE(readiness.IsPending());
    EXPECT_EQ(readiness.Frames(), 3u);
    EXPECT_FALSE(readiness.Update(true, true, kFrameSeconds)) << "the scene becomes ready once";
}

// The wait has no clock of its own: a recipe Held past any time keeps the scene pending, and
// the recipe's own hold budget ends the wait.
TEST(PlayerStartupReadiness, TheRecipeWaitEndsOnlyWhenTheRecipesSettle)
{
    constexpr float64 kLongerThanAnyHoldBudget = 3600.0;
    PlayerStartupReadiness readiness;
    readiness.Begin();

    EXPECT_FALSE(readiness.Update(true, false, kLongerThanAnyHoldBudget));
    EXPECT_TRUE(readiness.IsPending());
    EXPECT_TRUE(readiness.Update(true, true, kFrameSeconds));
    EXPECT_FALSE(readiness.IsPending());
}

// The world first draws when the startup scene is ready to show: the Player reveals the load at Ready,
// and SceneLoaderTests prove what PauseWorldDrawing does to the world.
TEST(PlayerStartupReadiness, TheStartupLoadPausesWorldDrawingUntilTheSceneIsReadyToShow)
{
    const SceneLoadRequest request = MakeStartupSceneLoadRequest("Scenes/Main.scene", [](SceneLoadInstantiated&) {});

    EXPECT_TRUE(request.PauseWorldDrawing);
    EXPECT_EQ(request.Reveal, SceneRevealPolicy::AtReady) << "nothing in the Player releases a held load";
    EXPECT_EQ(request.Mode, SceneLoadMode::Single);
    EXPECT_EQ(request.Scene, std::filesystem::path("Scenes/Main.scene"));
    EXPECT_TRUE(request.OnInstantiated);
}

class StartupTestApplication final : public Application
{
  public:
    using Application::Application;
};

// A simulation system: the tick of the first step that sees the startup scene's entity.
class SceneTickProbe final : public ECS::ISystem
{
  public:
    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;

    void Update(ECS::World& world, float32) override
    {
        if (FirstTick)
            return;
        world.Query<ECS::Read<Components::Name>>().Each(
            [this, &world](const Components::Name& name)
            {
                if (name.View() == kSceneEntity)
                    FirstTick = world.GetSimulationClock().GetTick();
            });
    }
    const char* GetName() const override { return "PlayerStartupReadinessTests.SceneTickProbe"; }

    std::optional<uint64> FirstTick;
};

// A game's native system: the tick its OnStart sees.
class StartTickProbe final : public NativeScripting::IUserSystem
{
  public:
    void OnStart(ECS::World& world) override { StartTick = world.GetSimulationClock().GetTick(); }
    void OnUpdate(ECS::World&, float) override {}
    void OnDestroy(ECS::World&) override {}

    std::optional<uint64> StartTick;
};

// The frames that run before the startup scene arrives, as a slow asset scan or scene read gives, and the
// `--fixed-fps` rate. A frame at 144 fps is not a whole number of 60 Hz steps.
struct StartupTickCase
{
    int FramesBefore = 0;
    float64 FixedFps = 0.0;
};

// A headless engine with the engine's schedule, physics included, as `Player --headless --fixed-fps` runs.
class PlayerStartupSceneTick : public ::testing::TestWithParam<StartupTickCase>
{
  protected:
    void SetUp() override
    {
        m_Root = fs::temp_directory_path() / ("player-startup-tick-" + GUID::Generate().ToString());
        fs::create_directories(m_Root / "Assets/Scenes");
        std::ofstream(m_Root / "Assets/Scenes/Startup.scene", std::ios::binary)
            << "[scene name=\"Startup\" version=1]\n[entity id=\"gate\"]\nName.value = \"" << kSceneEntity << "\"\n";

        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scripts);
        ApplicationConfig config{};
        config.Name = "PlayerStartupSceneTick";
        config.WorkspaceDirectory = m_Root.string();
        config.AssetDirectory = "Assets";
        config.Headless = true;
        m_Application = std::make_unique<StartupTestApplication>(config);
        ASSERT_TRUE(m_Application->Initialize());
        EngineCore::GetInstance().GetAssetManager().WaitForStartupScan(kAssetSourceAliasProject);
        m_Host = std::make_unique<RuntimeHost>(*m_Application, RuntimeHostDesc{}, RuntimeHostHooks{});
        ASSERT_TRUE(m_Host->InitWindow());
        ASSERT_TRUE(m_Host->InitRendering());
        m_Application->SetFixedFrameRate(GetParam().FixedFps);
    }

    void TearDown() override
    {
        if (ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld())
            NativeScripting::StopUserSystems(*world);
        NativeScripting::ClearUserSystems();
        if (m_Host)
            m_Host->Shutdown();
        m_Host.reset();
        if (m_Application)
            m_Application->Shutdown();
        m_Application.reset();
        std::error_code ec;
        fs::remove_all(m_Root, ec);
    }

    fs::path m_Root;
    std::unique_ptr<StartupTestApplication> m_Application;
    std::unique_ptr<RuntimeHost> m_Host;
    StartTickProbe m_Game;
};

TEST_P(PlayerStartupSceneTick, TheStartupSceneStartsTheClockAtTickZeroHoweverManyFramesRanBeforeIt)
{
    Engine::Renderer::RenderingLoop* loop = EngineCore::GetInstance().GetRenderingLoop();
    ASSERT_NE(loop, nullptr);
    SceneTickProbe* probe = loop->GetSystemManager()->AddSystem<SceneTickProbe>();
    const NativeScripting::ScopedUserSystem registration(
        m_Game, {.Name = "PlayerStartupReadinessTests.StartTickProbe"});
    for (int frame = 0; frame < GetParam().FramesBefore; ++frame)
        m_Application->Tick();

    std::optional<uint64> instantiatedTick;
    std::optional<float64> instantiatedAlpha;
    SceneLoadOperation load = EngineCore::GetInstance().GetSceneLoader().Load(MakeStartupSceneLoadRequest(
        "Scenes/Startup.scene", [&instantiatedTick, &instantiatedAlpha](SceneLoadInstantiated& instantiated)
        {
            instantiatedTick = instantiated.World().GetSimulationClock().GetTick();
            instantiatedAlpha = instantiated.World().GetSimulationClock().GetAlpha();
        }));
    for (int frame = 0; frame < kFrameCap && !probe->FirstTick; ++frame)
        m_Application->Tick();

    ASSERT_TRUE(probe->FirstTick) << "no simulation step saw the startup scene in " << kFrameCap << " frames";
    EXPECT_EQ(instantiatedTick, 0u) << "the Player's OnInstantiated runs after the clock starts again";
    EXPECT_EQ(m_Game.StartTick, 0u) << "a native system's OnStart sees tick 0";
    EXPECT_EQ(*probe->FirstTick, 1u) << "the first simulation step that sees the startup scene is tick 1";
    // The clock keeps only the part of one frame below a step, so the steps after the scene do not
    // depend on the frames before it.
    const float64 step = EngineCore::GetInstance().GetPrimaryWorld()->GetSimulationClock().GetFixedDeltaSeconds();
    const float64 stepsInFrame = 1.0 / GetParam().FixedFps / step;
    EXPECT_NEAR(instantiatedAlpha.value_or(-1.0), stepsInFrame - std::floor(stepsInFrame + kStepPartTolerance),
                kStepPartTolerance);
}

INSTANTIATE_TEST_SUITE_P(FramesBeforeTheScene, PlayerStartupSceneTick,
                         ::testing::Values(StartupTickCase{2, 60.0}, StartupTickCase{9, 60.0},
                                           StartupTickCase{2, 144.0}, StartupTickCase{5, 144.0}));

// A headless host draws no frame, so its world keeps no step poses: through the startup scene's steps the
// world has no step hooks.
class PlayerHeadlessStepPoses : public PlayerStartupSceneTick
{
};

TEST_P(PlayerHeadlessStepPoses, AHeadlessHostInstallsNoStepHooks)
{
    Engine::Renderer::RenderingLoop* loop = EngineCore::GetInstance().GetRenderingLoop();
    ASSERT_NE(loop, nullptr);
    SceneTickProbe* probe = loop->GetSystemManager()->AddSystem<SceneTickProbe>();
    SceneLoadOperation load = EngineCore::GetInstance().GetSceneLoader().Load(
        MakeStartupSceneLoadRequest("Scenes/Startup.scene", [](SceneLoadInstantiated&) {}));
    for (int frame = 0; frame < kFrameCap && !probe->FirstTick; ++frame)
        m_Application->Tick();
    for (int frame = 0; frame < 8; ++frame)
        m_Application->Tick();

    ASSERT_TRUE(probe->FirstTick) << "no simulation step saw the startup scene in " << kFrameCap << " frames";
    ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    ASSERT_NE(world, nullptr);
    EXPECT_FALSE(world->GetSimulationClock().GetDrawBetweenSteps());
    EXPECT_EQ(world->GetStepHooks().EndStep, nullptr);
}

INSTANTIATE_TEST_SUITE_P(OneRate, PlayerHeadlessStepPoses, ::testing::Values(StartupTickCase{2, 144.0}));

} // namespace
} // namespace GameEngine
