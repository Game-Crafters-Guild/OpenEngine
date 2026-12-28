// Play mode and the scene loader: the scene loads that a play session requested end when Play stops.

#include <gtest/gtest.h>

#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "EditorChangeNotifications.h"
#include "Engine/Loading/SceneLoader.h"
#include "PlayMode/PlayModeManager.h"
#include "UndoRedo/UndoRedoService.h"

namespace
{

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;
using GameEngine::EventSubscription;
using GameEngine::SceneLoader;
using GameEngine::SceneLoadOperation;
using GameEngine::Editor::EditorChangeNotifications;
using GameEngine::Editor::PlayModeManager;
using GameEngine::Editor::PlayModeState;

class PlayModeSceneLoadTests : public ::testing::Test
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
};

} // namespace

// A load that the game requests in Play is cancelled when Play stops, so it never starts in edit mode
// and never keeps the edit-time Game View hidden.
TEST_F(PlayModeSceneLoadTests, StopCancelsTheLoadsThatThePlaySessionRequested)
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
    playMode.SetWorld(world);

    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    SceneLoader& loader = EngineCore::GetInstance().GetSceneLoader();
    SceneLoadOperation load = loader.Load({.Scene = "Scenes/Level.scene", .PauseWorldDrawing = true});
    bool cancelled = false;
    const EventSubscription cancelledSub = load.Cancelled() += [&] { cancelled = true; };
    ASSERT_TRUE(loader.IsLoading());

    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_FALSE(loader.IsLoading()) << "a load of the play session goes on in edit mode";
    EXPECT_TRUE(cancelled);
}
