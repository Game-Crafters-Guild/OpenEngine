// Play mode and script audio mute: exiting play mode clears script mute without altering the
// editor's Audio Enabled mute state.

#include <gtest/gtest.h>

#include "Audio/AudioScriptApi.h"
#include "Audio/AudioSystem.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "EditorChangeNotifications.h"
#include "PlayMode/PlayModeManager.h"
#include "UndoRedo/UndoRedoService.h"

namespace
{

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;
using GameEngine::Audio::AudioSystem;
using GameEngine::Editor::EditorChangeNotifications;
using GameEngine::Editor::PlayModeManager;
using GameEngine::Editor::PlayModeState;
namespace AudioScript = GameEngine::Audio::Script;

class PlayModeAudioMuteTests : public ::testing::Test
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

    void SetUp() override
    {
        if (AudioSystem* audio = EngineCore::GetInstance().GetAudioSystem())
        {
            m_PreviousMasterMuted = audio->IsMasterMuted();
            m_PreviousScriptMuted = audio->IsScriptMuted();
            audio->SetMasterMuted(false);
            audio->SetScriptMuted(false);
        }
    }

    void TearDown() override
    {
        if (AudioSystem* audio = EngineCore::GetInstance().GetAudioSystem())
        {
            audio->SetMasterMuted(m_PreviousMasterMuted);
            audio->SetScriptMuted(m_PreviousScriptMuted);
        }
    }

    bool m_PreviousMasterMuted = false;
    bool m_PreviousScriptMuted = false;
};

} // namespace

TEST_F(PlayModeAudioMuteTests, StopClearsScriptMuteWithoutAlteringEditorAudioMute)
{
    AudioSystem* audio = EngineCore::GetInstance().GetAudioSystem();
    ASSERT_NE(audio, nullptr);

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

    // Editor Audio Enabled is on: script mute clears on Play exit and leaves editor mute off.
    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    AudioScript::SetMasterMuted(*audio, true);
    EXPECT_TRUE(AudioScript::IsMasterMuted(*audio));
    EXPECT_TRUE(audio->IsScriptMuted());
    EXPECT_FALSE(audio->IsMasterMuted());

    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_FALSE(AudioScript::IsMasterMuted(*audio));
    EXPECT_FALSE(audio->IsScriptMuted());
    EXPECT_FALSE(audio->IsMasterMuted());

    // Editor Audio Enabled is off: script unmute cannot clear it, and Play exit keeps it off.
    audio->SetMasterMuted(true);
    playMode.EnterPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Play);
    AudioScript::SetMasterMuted(*audio, false);
    EXPECT_TRUE(audio->IsMasterMuted());
    AudioScript::SetMasterMuted(*audio, true);
    EXPECT_TRUE(audio->IsScriptMuted());

    playMode.ExitPlayMode();
    ASSERT_EQ(playMode.GetState(), PlayModeState::Edit);
    EXPECT_FALSE(audio->IsScriptMuted());
    EXPECT_TRUE(audio->IsMasterMuted());
}
