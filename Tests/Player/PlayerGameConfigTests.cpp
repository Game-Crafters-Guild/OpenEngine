// Which configuration a run of the Player uses: the game.config that --config names or the build staged, else the
// settings of the project that --asset-root points into.

#include "PlayerGameConfig.h"

#include "Engine/Rendering/AntiAliasing.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{

using GameEngine::GameConfig;
using GameEngine::LoadPlayerGameConfig;

class PlayerGameConfig : public ::testing::Test
{
  protected:
    static void WriteFile(const fs::path& path, const std::string& text)
    {
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
    }

    void AuthorProjectSettings() const
    {
        WriteFile(m_Project / ".Editor" / "ProjectSettings.json", R"({
  "build.gameName": "Project Probe",
  "build.globalScenes": "Scenes/Menu.scene\nScenes/Level.scene",
  "project.startupScene": "Scenes/Level.scene",
  "window.width": 1280,
  "rendering": { "aaMode": "msaa", "lodMode": "coverage", "directionalShadowResolution": 8192,
                 "hdr": { "enabled": true }, "activeRenderPipeline": "RenderPipelines/Probe.rendergraph" },
  "uiScale": { "mode": "fit" }
})");
    }

    GameEngine::TestUtils::ScopedTempDir m_Scratch{GameEngine::TestUtils::MakeUniqueTempDirectory("PlayerGameConfig")};
    fs::path m_StagedConfig = m_Scratch.Path() / "Player" / "game.config";
    fs::path m_Project = m_Scratch.Path() / "Project";
    fs::path m_AssetRoot = m_Project / "Assets";
};

TEST_F(PlayerGameConfig, ARunOnAProjectsAssetsUsesTheProjectsSettingsAndStartupScene)
{
    AuthorProjectSettings();

    const GameConfig config = LoadPlayerGameConfig(m_StagedConfig, /*configFromArguments=*/false, m_AssetRoot);

    EXPECT_EQ(config.gameName, "Project Probe");
    EXPECT_EQ(config.startupScene, "Scenes/Menu.scene");
    EXPECT_EQ(config.renderPipeline, "RenderPipelines/Probe.rendergraph");
    EXPECT_EQ(config.windowWidth, 1280u);
    EXPECT_EQ(config.renderQuality.AAMode, GameEngine::Engine::Renderer::AntiAliasingMode::MSAA);
    EXPECT_EQ(config.lodSelection.SelectionMode, GameEngine::Rendering::LodSelectionMode::Coverage);
    EXPECT_EQ(config.directionalShadows.Resolution, 8192u);
    EXPECT_TRUE(config.hdrEnabled);
    EXPECT_EQ(config.uiScale.mode, GameEngine::UI::UIScaleMode::Fit);
}

TEST_F(PlayerGameConfig, AStagedGameConfigWinsOverTheProjectsSettings)
{
    AuthorProjectSettings();
    WriteFile(m_StagedConfig, R"({ "gameName": "Staged Game", "startupScene": "Staged.scene" })");

    const GameConfig config = LoadPlayerGameConfig(m_StagedConfig, /*configFromArguments=*/false, m_AssetRoot);

    EXPECT_EQ(config.gameName, "Staged Game");
    EXPECT_EQ(config.startupScene, "Staged.scene");
    EXPECT_FALSE(config.hdrEnabled);
}

// The Player refuses to start when the file that --config names is missing, so the project must not stand in for it.
TEST_F(PlayerGameConfig, AConfigFromTheCommandLineWinsAlsoWhenItsFileIsMissing)
{
    AuthorProjectSettings();
    const fs::path named = m_Scratch.Path() / "named.config";
    EXPECT_EQ(LoadPlayerGameConfig(named, /*configFromArguments=*/true, m_AssetRoot).gameName, GameConfig{}.gameName);

    WriteFile(named, R"({ "gameName": "Named Game" })");
    const GameConfig config = LoadPlayerGameConfig(named, /*configFromArguments=*/true, m_AssetRoot);
    EXPECT_EQ(config.gameName, "Named Game");
    EXPECT_TRUE(config.startupScene.empty());
}

TEST_F(PlayerGameConfig, AProjectWithNoSettingsFileKeepsTheDefaultsAndOneWarningNamesTheFile)
{
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);

    const GameConfig config = LoadPlayerGameConfig(m_StagedConfig, /*configFromArguments=*/false, m_AssetRoot);
    Logger::Log::Flush();

    EXPECT_EQ(config.gameName, GameConfig{}.gameName);
    EXPECT_TRUE(config.startupScene.empty());
    ASSERT_EQ(lines.size(), 1u);
    const std::string settingsFile = GameEngine::PathToUtf8(m_Project / ".Editor" / "ProjectSettings.json");
    EXPECT_NE(lines[0].find("no settings file '" + settingsFile + "'"), std::string::npos) << lines[0];
}

} // namespace
