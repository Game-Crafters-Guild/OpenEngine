// The play-mode pause pauses the world clock for the editor, and Resume removes that pause; the game's pause
// and time scale stay. Stop puts the clock back as Play found it, with no pause. Play turns on the C# bridge; the
// pause stops it and the physics and audio systems and keeps the Animation system on; Stop turns the bridge off.

#include <cstdint>

#include <gtest/gtest.h>

#include "Core/Application.h"
#include "Core/Engine.h"

#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "EditorChangeNotifications.h"
#include "ECSModules/Audio/Systems/AudioListenerSystem.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "PlayModeEditingWorldFixture.h"
#include "PhysicsECS/Systems/PhysicsWritebackSystem.h"
#include "PlayMode/PlayModeManager.h"
#include "Scripting/ManagedSystemBridge.h"
#include "TestUserSystem.h"
#include "UndoRedo/UndoRedoService.h"

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;
using GameEngine::Editor::EditorChangeNotifications;
using GameEngine::Editor::PlayModeManager;
using GameEngine::Editor::PlayModeState;
using GameEngine::Editor::PlayModeEditingWorldTesting::RunsNow;
using GameEngine::ECS::SimulationClock;
using PauseSource = GameEngine::ECS::SimulationClock::PauseSource;

namespace
{

// The clock settings of the editing session before Play, apart from the defaults.
constexpr double kEditTimeScale = 0.5;
constexpr double kEditFixedDeltaSeconds = 1.0 / 30.0;
constexpr std::uint32_t kEditMaxStepsPerFrame = 2;

void ExpectClockAsBeforePlay(const SimulationClock& clock, const char* when)
{
    EXPECT_EQ(clock.GetTimeScale(), kEditTimeScale) << when;
    EXPECT_EQ(clock.GetFixedDeltaSeconds(), kEditFixedDeltaSeconds) << when;
    EXPECT_EQ(clock.GetMaxStepsPerFrame(), kEditMaxStepsPerFrame) << when;
    EXPECT_FALSE(clock.IsPaused()) << when;
}

class PlayModePauseTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    // Runs after a failed ASSERT too, so the next test gets the clock's default settings, not paused, and no
    // rendering loop.
    void TearDown() override
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (GameEngine::ECS::World* world = engine.GetPrimaryWorld())
        {
            SimulationClock& clock = world->GetSimulationClock();
            clock.SetTimeScale(1.0);
            clock.SetFixedDeltaSeconds(SimulationClock::kDefaultFixedDeltaSeconds);
            clock.SetMaxStepsPerFrame(SimulationClock::kDefaultMaxStepsPerFrame);
            clock.Resume(PauseSource::Game);
            clock.Resume(PauseSource::Editor);
        }
        engine.DisableRenderingLoop();
        GameEngine::NativeScripting::ClearUserSystems();
    }
};

class PlayModeDeltaProbe final : public GameEngine::NativeScripting::IUserSystem
{
  public:
    void OnStart(GameEngine::ECS::World&) override {}
    void OnUpdate(GameEngine::ECS::World&, float dt) override
    {
        ++UpdateCount;
        LastDelta = dt;
    }
    void OnDestroy(GameEngine::ECS::World&) override {}

    int UpdateCount = 0;
    float LastDelta = -1.0f;
};

} // namespace

TEST_F(PlayModePauseTests, PauseStopsTheWorldClockAndResumeKeepsTheGamesTimeScaleAndPause)
{
    GameEngine::Editor::UndoRedoService undo;
    EditorChangeNotifications notifications;
    PlayModeManager playMode;
    playMode.SetUndoRedo(&undo);
    playMode.SetChangeNotifications(&notifications);
    GameEngine::ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    world->Clear();
    world->AddComponentImmediate(world->CreateEntity(), GameEngine::Components::Transform{});
    world->ProcessCommands();
    GameEngine::ECS::SimulationClock& clock = world->GetSimulationClock();
    clock.SetTimeScale(0.5);
    playMode.SetWorld(world);

    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    playMode.TogglePause();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Paused);
    EXPECT_TRUE(clock.IsPaused()) << "the pause stops gameplay time";
    EXPECT_EQ(clock.GetTimeScale(), 0.5) << "the pause keeps the time scale the game set before it";
    playMode.TogglePause();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    EXPECT_FALSE(clock.IsPaused()) << "resume starts gameplay time";
    EXPECT_EQ(clock.GetTimeScale(), 0.5) << "the time scale the game set before the pause";

    playMode.TogglePause();
    clock.SetTimeScale(0.25);
    clock.Pause(PauseSource::Game);
    playMode.TogglePause();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    EXPECT_TRUE(clock.IsPaused()) << "resume keeps the game's pause";
    EXPECT_EQ(clock.GetTimeScale(), 0.25) << "resume keeps the time scale the game set during the pause";

    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Edit);
}

// A game's step, step cap, time scale and pause end with play, and the editor's pause ends with it too.
TEST_F(PlayModePauseTests, StopPutsTheClockBackAsPlayFoundItWithNoPause)
{
    GameEngine::Editor::UndoRedoService undo;
    EditorChangeNotifications notifications;
    PlayModeManager playMode;
    playMode.SetUndoRedo(&undo);
    playMode.SetChangeNotifications(&notifications);
    GameEngine::ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    world->Clear();
    world->AddComponentImmediate(world->CreateEntity(), GameEngine::Components::Transform{});
    world->ProcessCommands();
    SimulationClock& clock = world->GetSimulationClock();
    ASSERT_TRUE(clock.SetTimeScale(kEditTimeScale));
    ASSERT_TRUE(clock.SetFixedDeltaSeconds(kEditFixedDeltaSeconds));
    ASSERT_TRUE(clock.SetMaxStepsPerFrame(kEditMaxStepsPerFrame));
    playMode.SetWorld(world);

    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    ASSERT_TRUE(clock.SetTimeScale(2.0));
    ASSERT_TRUE(clock.SetFixedDeltaSeconds(1.0 / 120.0));
    ASSERT_TRUE(clock.SetMaxStepsPerFrame(8));
    clock.Pause(PauseSource::Game);
    playMode.TogglePause();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Paused);
    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Edit);
    ExpectClockAsBeforePlay(clock, "stop puts back the clock from before play and removes both pauses");

    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    ExpectClockAsBeforePlay(clock, "the next play starts from the clock before the last play");
    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Edit);
}

TEST_F(PlayModePauseTests, PauseStopsThePhysicsSystemsAndKeepsTheAnimationSystemOn)
{
    EngineCore& engine = EngineCore::GetInstance();
    ASSERT_TRUE(engine.EnableRenderingLoop(nullptr));
    GameEngine::ECS::SystemManager* systems = engine.GetRenderingLoop()->GetSystemManager();
    ASSERT_NE(systems, nullptr);
    const GameEngine::ECS::ISystem* physics = systems->GetSystem<GameEngine::PhysicsECS::PhysicsWritebackSystem>();
    const GameEngine::ECS::ISystem* animation = systems->GetSystem<GameEngine::Engine::Renderer::AnimationSystem>();
    ASSERT_NE(physics, nullptr);
    ASSERT_NE(animation, nullptr);
    // The schedule has the audio systems only when the engine opened an audio device.
    const GameEngine::ECS::ISystem* audio = systems->GetSystem<GameEngine::Engine::Audio::AudioListenerSystem>();
    GameEngine::Editor::UndoRedoService undo;
    EditorChangeNotifications notifications;
    PlayModeManager playMode;
    playMode.SetUndoRedo(&undo);
    playMode.SetChangeNotifications(&notifications);
    GameEngine::ECS::World* world = engine.GetPrimaryWorld();
    ASSERT_NE(world, nullptr);
    world->Clear();
    world->AddComponentImmediate(world->CreateEntity(), GameEngine::Components::Transform{});
    world->ProcessCommands();
    playMode.SetWorld(world);

    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    playMode.TogglePause();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Paused);
    EXPECT_FALSE(physics->IsEnabled()) << "the physics writeback would write over an edit to a body";
    EXPECT_TRUE(RunsNow(*animation)) << "the stopped clock holds the pose";
    if (audio)
    {
        EXPECT_FALSE(audio->IsEnabled()) << "the audio engine plays when the clock stops";
    }
    playMode.TogglePause();
    EXPECT_TRUE(physics->IsEnabled()) << "resume restarts physics";

    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Edit);
}

TEST_F(PlayModePauseTests, PlayEnablesTheBridgeAndPauseAndStopTurnItOff)
{
    EngineCore& engine = EngineCore::GetInstance();
    ASSERT_TRUE(engine.EnableRenderingLoop(nullptr));
    GameEngine::ECS::SystemManager* systems = engine.GetRenderingLoop()->GetSystemManager();
    ASSERT_NE(systems, nullptr);
    GameEngine::Editor::UndoRedoService undo;
    EditorChangeNotifications notifications;
    PlayModeManager playMode;
    playMode.SetUndoRedo(&undo);
    playMode.SetChangeNotifications(&notifications);
    GameEngine::ECS::World* world = engine.GetPrimaryWorld();
    ASSERT_NE(world, nullptr);
    world->Clear();
    playMode.SetWorld(world);

    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    const GameEngine::ECS::ISystem* bridge = systems->GetSystem<GameEngine::ManagedSystemBridge>();
    const GameEngine::ECS::ISystem* simBridge = systems->GetSystem<GameEngine::ManagedSimulationBridge>();
    ASSERT_NE(bridge, nullptr) << "Play runs the C# systems in the frame's system pass, as the Player does";
    ASSERT_NE(simBridge, nullptr) << "Play binds ManagedSimulationBridge for fixed-step C# systems";
    EXPECT_TRUE(bridge->IsEnabled());
    EXPECT_TRUE(simBridge->IsEnabled());
    ASSERT_TRUE(world->GetSimulationClock().SetDriftDilation(1.25));
    playMode.TogglePause();
    EXPECT_FALSE(bridge->IsEnabled()) << "a C# system would write over an edit made while paused";
    EXPECT_FALSE(simBridge->IsEnabled()) << "fixed-step C# systems also pause with Play";
    playMode.TogglePause();
    EXPECT_TRUE(bridge->IsEnabled()) << "resume restarts the C# systems";
    EXPECT_TRUE(simBridge->IsEnabled()) << "resume restarts fixed-step C# systems";
    const auto systemCount = systems->GetSequentialSystemCount();
    playMode.ExitPlayMode();
    EXPECT_FALSE(RunsNow(*bridge)) << "the C# systems do not run in edit mode";
    EXPECT_FALSE(RunsNow(*simBridge)) << "fixed-step C# systems do not run in edit mode";
    EXPECT_DOUBLE_EQ(world->GetSimulationClock().GetDriftDilation(), 1.0)
        << "ExitPlayMode restores simulation clock drift dilation";

    playMode.EnterPlayMode();
    EXPECT_EQ(systems->GetSystem<GameEngine::ManagedSystemBridge>(), bridge) << "the next Play uses the same bridge";
    EXPECT_EQ(systems->GetSystem<GameEngine::ManagedSimulationBridge>(), simBridge);
    EXPECT_EQ(systems->GetSequentialSystemCount(), systemCount) << "a second bridge ticks the C# systems twice a frame";
    EXPECT_TRUE(bridge->IsEnabled());
    EXPECT_TRUE(simBridge->IsEnabled());
    playMode.ExitPlayMode();
}

TEST_F(PlayModePauseTests, PlayModeTickPassesWorldGameplayDeltaToNativeUserSystems)
{
    constexpr float kFrameSeconds = 0.016f;
    constexpr float kHitchSeconds = 1.0f;
    constexpr float kMaxFrameDelta = static_cast<float>(SimulationClock::kMaxFrameDeltaSeconds);

    GameEngine::Editor::UndoRedoService undo;
    EditorChangeNotifications notifications;
    PlayModeManager playMode;
    playMode.SetUndoRedo(&undo);
    playMode.SetChangeNotifications(&notifications);
    GameEngine::ECS::World* world = EngineCore::GetInstance().EnsurePrimaryWorld();
    ASSERT_NE(world, nullptr);
    world->Clear();
    world->AddComponentImmediate(world->CreateEntity(), GameEngine::Components::Transform{});
    world->ProcessCommands();
    playMode.SetWorld(world);

    GameEngine::NativeScripting::ClearUserSystems();
    PlayModeDeltaProbe probe;
    const GameEngine::NativeScripting::ScopedUserSystem registration(probe, {.Name = "PlayModeDeltaProbe"});

    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);

    SimulationClock& clock = world->GetSimulationClock();
    playMode.Tick(kFrameSeconds);
    EXPECT_EQ(probe.UpdateCount, 1);
    EXPECT_FLOAT_EQ(probe.LastDelta, kFrameSeconds);

    ASSERT_TRUE(clock.SetTimeScale(0.0));
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    playMode.Tick(kFrameSeconds);
    EXPECT_EQ(probe.UpdateCount, 2);
    EXPECT_FLOAT_EQ(probe.LastDelta, 0.0f) << "game time scale 0 reaches native user systems in editor Play";

    ASSERT_TRUE(clock.SetTimeScale(0.5));
    playMode.Tick(kFrameSeconds);
    EXPECT_EQ(probe.UpdateCount, 3);
    EXPECT_FLOAT_EQ(probe.LastDelta, kFrameSeconds * 0.5f);

    clock.Pause(PauseSource::Game);
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    playMode.Tick(kFrameSeconds);
    EXPECT_EQ(probe.UpdateCount, 4);
    EXPECT_FLOAT_EQ(probe.LastDelta, 0.0f) << "game pause reaches native user systems in editor Play";

    clock.Resume(PauseSource::Game);
    ASSERT_TRUE(clock.SetTimeScale(1.0));
    playMode.Tick(kHitchSeconds);
    EXPECT_EQ(probe.UpdateCount, 5);
    EXPECT_FLOAT_EQ(probe.LastDelta, kMaxFrameDelta) << "hitch delta clamps to SimulationClock::kMaxFrameDeltaSeconds";

    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Edit);
}
