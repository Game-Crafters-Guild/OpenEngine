// The top toolbar Play button's tooltip states when editor audio is muted,
// on startup from saved preferences and whenever the audio state toggles.

#include "UI/Controls/EditorTopToolbar.h"

#include "Audio/AudioSystem.h"
#include "Core/Engine.h"
#include "Editor/Settings/AudioEnabledSettings.h"
#include "EditorPanelIds.h"
#include "Platform/Process.h"
#include "PlayMode/PlayButtonMenu.h"
#include "UI/Controls/Button.h"

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{

using GameEngine::Button;
using GameEngine::ContextMenuManipulator;
using GameEngine::EditorTopToolbar;
using GameEngine::EngineCore;
using GameEngine::UIElement;
namespace Audio = GameEngine::Audio;
namespace Editor = GameEngine::Editor;
namespace EditorPanelIds = GameEngine::EditorPanelIds;
namespace Platform = GameEngine::Platform;

constexpr const char* kPlayEnabledTooltip = "Play. Right-click for options.";
constexpr const char* kPlayMutedTooltip = "Play. Audio muted. Right-click for options.";
constexpr const char* kAudioEnabledLabel = "Audio Enabled";

void SetUserDataRoot(const std::string& root)
{
#ifdef _WIN32
    _putenv_s("GE_EDITOR_USER_DATA_ROOT", root.c_str());
#else
    if (root.empty())
        unsetenv("GE_EDITOR_USER_DATA_ROOT");
    else
        setenv("GE_EDITOR_USER_DATA_ROOT", root.c_str(), 1);
#endif
}

class EditorTopToolbarTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        if (const char* previous = std::getenv("GE_EDITOR_USER_DATA_ROOT"))
            m_PreviousRoot = previous;
        m_UserDataRoot = std::filesystem::temp_directory_path() /
                         ("EditorTopToolbarTests_user_data_" +
                          std::to_string(Platform::GetCurrentProcessId()));
        std::filesystem::remove_all(m_UserDataRoot);
        std::filesystem::create_directories(m_UserDataRoot);
        SetUserDataRoot(m_UserDataRoot.string());

        if (Audio::AudioSystem* audio = EngineCore::GetInstance().GetAudioSystem())
        {
            m_HadAudioSystem = true;
            m_PreviousMuted = audio->IsMasterMuted();
            audio->SetMasterMuted(false);
        }
    }

    void TearDown() override
    {
        if (m_HadAudioSystem)
        {
            if (Audio::AudioSystem* audio = EngineCore::GetInstance().GetAudioSystem())
                audio->SetMasterMuted(m_PreviousMuted);
        }
        SetUserDataRoot(m_PreviousRoot);
        std::error_code ignored;
        std::filesystem::remove_all(m_UserDataRoot, ignored);
    }

    static Button* AddPlayButton(UIElement& root)
    {
        auto playButton = std::make_unique<Button>();
        playButton->SetId(EditorPanelIds::TopToolbarCenter4);
        Button* rawButton = playButton.get();
        root.AddChild(std::move(playButton));
        return rawButton;
    }

    std::filesystem::path m_UserDataRoot;
    std::string m_PreviousRoot;
    bool m_HadAudioSystem = false;
    bool m_PreviousMuted = false;
};

TEST_F(EditorTopToolbarTest, PlayButtonTooltipMatchesAudioMuteState)
{
    UIElement root;
    Button* playButton = AddPlayButton(root);

    EditorTopToolbar toolbar;
    toolbar.WireControls(&root, nullptr, {});
    ASSERT_EQ(toolbar.GetPlayButton(), playButton);
    EXPECT_EQ(playButton->GetTooltip(), kPlayEnabledTooltip);

    toolbar.SetAudioEnabled(false);
    EXPECT_EQ(playButton->GetTooltip(), kPlayMutedTooltip);

    toolbar.SetAudioEnabled(true);
    EXPECT_EQ(playButton->GetTooltip(), kPlayEnabledTooltip);
}

TEST_F(EditorTopToolbarTest, WireControlsAppliesSavedMutedAudioToPlayButtonTooltip)
{
    Editor::AudioEnabledSettings::Set(nullptr, false);

    UIElement root;
    Button* playButton = AddPlayButton(root);

    EditorTopToolbar toolbar;
    toolbar.WireControls(&root, nullptr, {});
    ASSERT_EQ(toolbar.GetPlayButton(), playButton);
    EXPECT_EQ(playButton->GetTooltip(), kPlayMutedTooltip);
}

TEST_F(EditorTopToolbarTest, PlayMenuAudioToggleUpdatesToolbarTooltip)
{
    UIElement root;
    Button* playButton = AddPlayButton(root);

    EditorTopToolbar toolbar;
    toolbar.WireControls(&root, nullptr, {});
    ASSERT_EQ(toolbar.GetPlayButton(), playButton);

    Audio::AudioSystem* audio = EngineCore::GetInstance().GetAudioSystem();
    const std::vector<ContextMenuManipulator::Item> items = Editor::PlayButtonMenuItems(
        audio, [&toolbar](bool enabled) { toolbar.SetAudioEnabled(enabled); });

    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items[0].Path, kAudioEnabledLabel);
    ASSERT_TRUE(items[0].State);
    ASSERT_TRUE(items[0].OnActivate);
    EXPECT_TRUE(items[0].State().Checked);
    EXPECT_EQ(playButton->GetTooltip(), kPlayEnabledTooltip);

    items[0].OnActivate();
    EXPECT_FALSE(items[0].State().Checked);
    EXPECT_EQ(playButton->GetTooltip(), kPlayMutedTooltip);

    items[0].OnActivate();
    EXPECT_TRUE(items[0].State().Checked);
    EXPECT_EQ(playButton->GetTooltip(), kPlayEnabledTooltip);
}

} // namespace
