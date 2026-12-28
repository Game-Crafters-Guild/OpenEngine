// Play mode and the player settings: when Play stops, the values and presets a game changed go
// back to the project's values and reach the renderers.

#include <gtest/gtest.h>

#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "EditorChangeNotifications.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Settings/PlayerSettings.h"
#include "Engine/Settings/PlayerSettingsHost.h"
#include "PlayMode/PlayModeManager.h"
#include "UndoRedo/UndoRedoService.h"

namespace
{

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;
using GameEngine::Editor::EditorChangeNotifications;
using GameEngine::Editor::PlayModeManager;
using GameEngine::Editor::PlayModeState;
using GameEngine::Settings::PlayerQualitySettings;
using GameEngine::Settings::PlayerSettings;
using GameEngine::Settings::PlayerSettingsHost;
using GameEngine::Settings::PlayerSettingsTargets;

class PlayModePlayerSettingsTests : public ::testing::Test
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

    // A device-less RenderServices stores what Apply sets. The targets go before it does.
    void SetUp() override
    {
        PlayerSettingsHost::SetShippedValues(Settings(), m_Shipped, {}, {4u, false});
        PlayerSettingsHost::SetTargets(Settings(), [this] { return Targets(); });
    }

    void TearDown() override { PlayerSettingsHost::SetTargets(Settings(), {}); }

    static PlayerSettings& Settings() { return EngineCore::GetInstance().GetPlayerSettings(); }

    PlayerSettingsTargets Targets()
    {
        PlayerSettingsTargets targets;
        targets.Renderers.push_back(&m_Renderer);
        return targets;
    }

    PlayerQualitySettings m_Shipped;
    GameEngine::Engine::Renderer::RenderServices m_Renderer;
};

} // namespace

TEST_F(PlayModePlayerSettingsTests, StopRestoresTheProjectValuesAndPresetsAndAppliesThem)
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
    PlayerQualitySettings deck = m_Shipped;
    deck.LodErrorBudgetPx = 30.0f;
    ASSERT_TRUE(Settings().SetPresets({{"Deck", deck}}, 0u));
    Settings().ResetToDefaults();
    Settings().Apply();
    ASSERT_FLOAT_EQ(m_Renderer.GetLODErrorBudgetPx(), 30.0f);

    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_EQ(Settings().GetQuality(), m_Shipped);
    ASSERT_EQ(Settings().GetPresets().size(), 3u) << "the game's presets stay after Stop";
    EXPECT_EQ(Settings().GetPresets()[0].Name, "Low");
    EXPECT_FLOAT_EQ(m_Renderer.GetLODErrorBudgetPx(), m_Shipped.LodErrorBudgetPx)
        << "Stop did not apply the project's values";
}
