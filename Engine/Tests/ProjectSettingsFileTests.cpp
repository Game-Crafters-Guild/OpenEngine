// The fixture writes the file at the literal path, not through ProjectSettingsFilePath,
// so a change of the function's result makes every reader miss its key.

#include "Assets/FbxLoaderOptions.h"
#include "Core/Engine.h"
#include "Engine/Build/GameConfig.h"
#include "Engine/GameUI/UIScaleProjectSettings.h"
#include "Engine/Rendering/AntiAliasing.h"
#include "Engine/Rendering/AntiAliasingProjectSettings.h"
#include "Engine/Rendering/DirectionalShadowProjectSettings.h"
#include "Engine/Rendering/LodProjectSettings.h"
#include "Engine/Rendering/RenderLayerNames.h"
#include "EngineLogCapture.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace
{

namespace fs = std::filesystem;
namespace gr = GameEngine::Rendering;
using GameEngine::EngineCore;
using GameEngine::ProjectSettingsFilePath;

TEST(ProjectSettingsFile, PathIsTheEditorFolderFileOfTheProjectRoot)
{
    const fs::path projectRoot = fs::path("made") / "project" / ".." / "project";

    EXPECT_EQ(ProjectSettingsFilePath(projectRoot).generic_string(), "made/project/.Editor/ProjectSettings.json");
}

class ProjectSettingsFileReaders : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Root = fs::temp_directory_path() / "ge_project_settings_file_readers";
        fs::remove_all(m_Root);
        m_PreviousWorkspaceRoot = EngineCore::GetInstance().GetWorkspaceRoot();
    }

    void TearDown() override
    {
        EngineCore::GetInstance().SetWorkspaceRoot(m_PreviousWorkspaceRoot);
        fs::remove_all(m_Root);
    }

    void AuthorProjectSettings(const std::string& json) const
    {
        const fs::path settingsPath = m_Root / ".Editor" / "ProjectSettings.json";
        fs::create_directories(settingsPath.parent_path());
        std::ofstream file(settingsPath, std::ios::binary);
        ASSERT_TRUE(file.is_open());
        file << json;
    }

    fs::path m_Root;
    fs::path m_PreviousWorkspaceRoot;
};

TEST_F(ProjectSettingsFileReaders, EveryEngineReaderReadsTheFileAtThePath)
{
    AuthorProjectSettings(std::string(R"({
  "schemaVersion": 1,
  "rendering": { "aaMode": "msaa", "lodMode": "coverage", "renderLayerNames": ["Ground"] },
  "uiScale": { "mode": "fit" },
  ")") + GameEngine::FbxLoaderOptions::kGenerateMissingTangentsKey + R"(": false
})");

    const gr::AntiAliasingProjectSettings antiAliasing = gr::AntiAliasingProjectSettings::Load(m_Root);
    EXPECT_TRUE(antiAliasing.ModeChosen);
    EXPECT_EQ(antiAliasing.AAMode, GameEngine::Engine::Renderer::AntiAliasingMode::MSAA);
    EXPECT_EQ(gr::LodProjectSettings::Load(m_Root).SelectionMode, gr::LodSelectionMode::Coverage);
    EXPECT_EQ(gr::RenderLayerNames::Load(m_Root).Authored(0), "Ground");
    EXPECT_EQ(GameEngine::UIScaleProjectSettings::Load(m_Root).mode, GameEngine::UI::UIScaleMode::Fit);

    EngineCore::GetInstance().SetWorkspaceRoot(m_Root);
    EXPECT_FALSE(GameEngine::ResolveFbxLoaderOptions(m_Root / "Assets" / "Model.fbx").GenerateMissingTangents);
}

// The keys are flat top-level keys, in the form the Editor's settings store writes them.
TEST_F(ProjectSettingsFileReaders, AProjectThatSetsEachFieldGetsTheSameValueInItsGameConfig)
{
    AuthorProjectSettings(R"({
  "build.gameName": "Settings Probe",
  "build.player.windowMode": "borderless",
  "window.width": 1280,
  "window.height": 720,
  "window.vsync": false,
  "import.autoGenerateLODs": false,
  "rendering": { "lodMode": "coverage", "renderLayerNames": ["Ground"], "hdr": { "enabled": true, "swapchainBitDepth": 16 },
                 "activeRenderPipeline": "RenderPipelines/Probe.rendergraph" },
  "uiScale": { "mode": "fit" }
})");

    const GameEngine::GameConfig config = GameEngine::LoadProjectGameConfig(m_Root);
    EXPECT_EQ(config.gameName, "Settings Probe");
    EXPECT_EQ(config.windowMode, GameEngine::WindowMode::BorderlessFullscreen);
    EXPECT_EQ(config.windowWidth, 1280u);
    EXPECT_EQ(config.windowHeight, 720u);
    EXPECT_FALSE(config.vsync);
    EXPECT_FALSE(config.lod.autoGenerate);
    EXPECT_TRUE(config.hdrEnabled);
    EXPECT_EQ(config.hdrSwapchainBitDepth, gr::HdrSwapchainBitDepth::Float16);
    EXPECT_EQ(config.lodSelection.SelectionMode, gr::LodSelectionMode::Coverage);
    EXPECT_EQ(config.renderLayerNames.Authored(0), "Ground");
    EXPECT_EQ(config.renderPipeline, "RenderPipelines/Probe.rendergraph");
    EXPECT_EQ(config.uiScale.mode, GameEngine::UI::UIScaleMode::Fit);
}

TEST_F(ProjectSettingsFileReaders, TheStartupSceneIsTheFirstBuildSceneElseTheProjectsStartupScene)
{
    AuthorProjectSettings(R"({ "build.globalScenes": "\n  Scenes/My Menu.scene \r\nScenes/Level.scene",
  "project.startupScene": "Scenes/Main.scene" })");
    EXPECT_EQ(GameEngine::LoadProjectGameConfig(m_Root).startupScene, "Scenes/My Menu.scene");

    AuthorProjectSettings(R"({ "build.globalScenes": " \n", "project.startupScene": "Scenes/Main.scene" })");
    EXPECT_EQ(GameEngine::LoadProjectGameConfig(m_Root).startupScene, "Scenes/Main.scene");

    AuthorProjectSettings("{}");
    EXPECT_TRUE(GameEngine::LoadProjectGameConfig(m_Root).startupScene.empty());
}

// The export writes the size and projection of the sun's shadow map into game.config, so a built game draws the sun's
// shadow as the Editor does.
TEST_F(ProjectSettingsFileReaders, AnExportCarriesTheSunsShadowMapSettingsIntoGameConfig)
{
    AuthorProjectSettings(R"({
  "rendering": { "directionalShadowResolution": 4096, "directionalShadowProjection": "stable" }
})");
    const fs::path shippedPath = m_Root / "game.config";
    ASSERT_TRUE(GameEngine::SaveGameConfig(shippedPath, GameEngine::LoadProjectGameConfig(m_Root)));

    std::ifstream file(shippedPath);
    const nlohmann::json shipped = nlohmann::json::parse(file, nullptr, /*allow_exceptions=*/false);
    ASSERT_TRUE(shipped.is_object()) << "game.config is not a JSON object";
    ASSERT_TRUE(shipped.contains("rendering"));
    const nlohmann::json& rendering = shipped["rendering"];
    ASSERT_TRUE(rendering.contains("directionalShadowResolution"))
        << "the export dropped the project's shadow map size, so a built game draws another size than the Editor";
    EXPECT_EQ(rendering["directionalShadowResolution"], 4096);
    ASSERT_TRUE(rendering.contains("directionalShadowProjection"));
    EXPECT_EQ(rendering["directionalShadowProjection"], "stable");
}

// A stored sun shadow setting that the readers cannot use is named once, with the value and the fix, by the export's
// reader of the project file and by the Player's reader of game.config.
TEST_F(ProjectSettingsFileReaders, AnUnusableSunShadowSettingIsNamedByTheExportAndByThePlayer)
{
    using GameEngine::TestLog::CountLinesContaining;
    using GameEngine::TestLog::FirstLineContaining;
    constexpr const char* kSteps = "not one of 1024, 2048, 4096 or 8192";
    constexpr const char* kPlace = "Project Settings > Rendering > Directional Shadows";
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);

    AuthorProjectSettings(R"({
  "rendering": { "directionalShadowResolution": 4096.0, "directionalShadowProjection": "fast" }
})");
    (void)GameEngine::LoadProjectGameConfig(m_Root);
    Logger::Log::Flush();
    const std::string size = FirstLineContaining(lines, "rendering.directionalShadowResolution is 4096.0");
    EXPECT_EQ(CountLinesContaining(lines, "rendering.directionalShadowResolution is"), 1u);
    EXPECT_NE(size.find("ProjectSettings.json"), std::string::npos) << size;
    EXPECT_NE(size.find(kSteps), std::string::npos) << size;
    const std::string usesDefault =
        "uses " + std::to_string(GameEngine::Rendering::DirectionalShadowProjectSettings::kDefaultResolution);
    EXPECT_NE(size.find(usesDefault), std::string::npos) << size;
    EXPECT_NE(size.find(kPlace), std::string::npos) << size;
    const std::string projection = FirstLineContaining(lines, "rendering.directionalShadowProjection is \"fast\"");
    EXPECT_NE(projection.find("not \"close\" or \"stable\""), std::string::npos) << projection;
    EXPECT_NE(projection.find(kPlace), std::string::npos) << projection;

    const fs::path shippedPath = m_Root / "game.config";
    {
        std::ofstream file(shippedPath, std::ios::binary);
        file << R"({ "rendering": { "directionalShadowResolution": true } })";
    }
    capture.Clear();
    (void)GameEngine::LoadGameConfig(shippedPath);
    Logger::Log::Flush();
    const std::string shipped = FirstLineContaining(lines, "rendering.directionalShadowResolution is true");
    EXPECT_NE(shipped.find("game.config"), std::string::npos) << shipped;
    EXPECT_NE(shipped.find(kSteps), std::string::npos) << shipped;

    AuthorProjectSettings(R"({ "rendering": { "directionalShadowResolution": 5000 } })");
    capture.Clear();
    EXPECT_EQ(GameEngine::LoadProjectGameConfig(m_Root).directionalShadows.Resolution, std::optional<uint32_t>(4096u));
    Logger::Log::Flush();
    EXPECT_NE(FirstLineContaining(lines, "rendering.directionalShadowResolution is 5000").find("uses 4096"),
              std::string::npos);

    AuthorProjectSettings(
        R"({ "rendering": { "directionalShadowResolution": 8192, "directionalShadowProjection": "stable" } })");
    capture.Clear();
    (void)GameEngine::LoadProjectGameConfig(m_Root);
    Logger::Log::Flush();
    EXPECT_EQ(CountLinesContaining(lines, "rendering.directionalShadow"), 0u) << "a usable setting was named";
}

TEST_F(ProjectSettingsFileReaders, AProjectWithNoSettingsFileGetsTheEngineDefaultsUnderItsFolderName)
{
    const GameEngine::GameConfig config = GameEngine::LoadProjectGameConfig(m_Root);
    EXPECT_EQ(config.gameName, GameEngine::PathToUtf8(m_Root.filename()));
    EXPECT_EQ(config.windowMode, GameEngine::WindowMode::Windowed);
    EXPECT_EQ(config.windowWidth, 1920u);
    EXPECT_EQ(config.windowHeight, 1080u);
    EXPECT_TRUE(config.vsync);
    EXPECT_TRUE(config.lod.autoGenerate);
    EXPECT_FALSE(config.hdrEnabled);
}

// A window size above the Player's window bound is clamped to it; a value below 1, or of the wrong type for any key,
// keeps the default.
TEST_F(ProjectSettingsFileReaders, AWindowSizeAboveTheBoundIsClampedAndAZeroOrAStringKeepsTheDefault)
{
    AuthorProjectSettings(R"({ "window.width": 7681, "window.height": 0 })");
    GameEngine::GameConfig config = GameEngine::LoadProjectGameConfig(m_Root);
    EXPECT_EQ(config.windowWidth, 7680u);
    EXPECT_EQ(config.windowHeight, 1080u);

    AuthorProjectSettings(R"({ "window.width": "1280", "window.height": -5, "window.vsync": "off",
  "build.gameName": 7, "build.player.windowMode": 2, "import.autoGenerateLODs": "no" })");
    config = GameEngine::LoadProjectGameConfig(m_Root);
    EXPECT_EQ(config.windowWidth, 1920u);
    EXPECT_EQ(config.windowHeight, 1080u);
    EXPECT_TRUE(config.vsync);
    EXPECT_EQ(config.gameName, GameEngine::PathToUtf8(m_Root.filename()));
    EXPECT_EQ(config.windowMode, GameEngine::WindowMode::Windowed);
    EXPECT_TRUE(config.lod.autoGenerate);
}

// The HDR keys have one form in a project's "rendering.hdr" and in a game.config's "hdr".
TEST_F(ProjectSettingsFileReaders, BothLoadersReadEachHdrKeyAndKeepTheDefaultForAValueThatIsNotANumber)
{
    const std::string hdr = R"({ "enabled": true, "mode": "hlg", "swapchainBitDepth": "fp16", "targetDisplay": 2,
  "metadata": { "maxMasteringLuminance": 4000, "minMasteringLuminance": 0.005, "maxContentLightLevel": 1500,
                "maxFrameAverageLightLevel": 600, "paperWhiteNits": "bright" } })";
    AuthorProjectSettings(R"({ "rendering": { "hdr": )" + hdr + " } }");
    const fs::path shippedPath = m_Root / "game.config";
    {
        std::ofstream file(shippedPath, std::ios::binary);
        file << R"({ "hdr": )" + hdr + " }";
    }

    const std::pair<const char*, GameEngine::GameConfig> loaded[] = {
        {"LoadProjectGameConfig", GameEngine::LoadProjectGameConfig(m_Root)},
        {"LoadGameConfig", GameEngine::LoadGameConfig(shippedPath)}};
    for (const auto& [loader, config] : loaded)
    {
        SCOPED_TRACE(loader);
        EXPECT_TRUE(config.hdrEnabled);
        EXPECT_EQ(config.hdrMode, gr::HdrOutputMode::HLG);
        EXPECT_EQ(config.hdrSwapchainBitDepth, gr::HdrSwapchainBitDepth::Float16);
        EXPECT_EQ(config.hdrTargetDisplay, 2);
        EXPECT_FLOAT_EQ(config.hdrStaticMetadata.maxMasteringLuminance, 4000.0f);
        EXPECT_FLOAT_EQ(config.hdrStaticMetadata.minMasteringLuminance, 0.005f);
        EXPECT_FLOAT_EQ(config.hdrStaticMetadata.maxContentLightLevel, 1500.0f);
        EXPECT_FLOAT_EQ(config.hdrStaticMetadata.maxFrameAverageLightLevel, 600.0f);
        EXPECT_FLOAT_EQ(config.hdrStaticMetadata.paperWhiteNits, gr::HdrStaticMetadata{}.paperWhiteNits);
    }
}

// A settings file the export cannot read, and a window size it does not use as written, each get one warning that
// names the file or the key, the stored value and what the game uses.
TEST_F(ProjectSettingsFileReaders, AFileThatIsNotJsonAndAWindowSizeNotUsedAsWrittenEachGetAWarning)
{
    using GameEngine::TestLog::CountLinesContaining;
    using GameEngine::TestLog::FirstLineContaining;
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    const std::string file = GameEngine::PathToUtf8(ProjectSettingsFilePath(m_Root));
    const std::string bound = "7680";
    const std::string aboveTheBound = "7681";

    AuthorProjectSettings(R"({ "window.width": 1280)");
    EXPECT_EQ(GameEngine::LoadProjectGameConfig(m_Root).windowWidth, 1920u);
    AuthorProjectSettings(R"({ "window.width": )" + aboveTheBound + R"(, "window.height": 720.5 })");
    EXPECT_EQ(GameEngine::LoadProjectGameConfig(m_Root).windowHeight, 1080u);
    Logger::Log::Flush();

    EXPECT_EQ(CountLinesContaining(lines, "is not a JSON object"), 1u);
    EXPECT_NE(FirstLineContaining(lines, "'" + file + "' is not a JSON object").find("fix the file or delete it"),
              std::string::npos);
    EXPECT_NE(FirstLineContaining(lines, "window.width is " + aboveTheBound).find("the game uses " + bound),
              std::string::npos);
    EXPECT_NE(FirstLineContaining(lines, "window.height is 720.5").find("the game uses 1080"), std::string::npos);
}

#ifndef _WIN32
// Permission bits do not close a file for its owner on Windows.
TEST_F(ProjectSettingsFileReaders, ASettingsFileThatCannotBeOpenedGetsAWarningThatNamesIt)
{
    using GameEngine::TestLog::CountLinesContaining;
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    AuthorProjectSettings(R"({ "window.width": 1280 })");
    const fs::path file = ProjectSettingsFilePath(m_Root);

    fs::permissions(file, fs::perms::none);
    const GameEngine::GameConfig config = GameEngine::LoadProjectGameConfig(m_Root);
    fs::permissions(file, fs::perms::owner_all);
    Logger::Log::Flush();

    EXPECT_EQ(config.windowWidth, 1920u);
    EXPECT_EQ(CountLinesContaining(lines, "could not open '" + GameEngine::PathToUtf8(file) + "'"), 1u);
}
#endif

// A size outside the Player's window bound is clamped to the bound with one warning, by the loader and by the
// Player's reader of a game.config. The game.config written from the loader's result gets no second warning.
TEST_F(ProjectSettingsFileReaders, AWindowSizeOutsideThePlayersBoundIsClampedWithOneWarningByEachReader)
{
    using GameEngine::TestLog::CountLinesContaining;
    using GameEngine::TestLog::FirstLineContaining;
    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);

    AuthorProjectSettings(R"({ "window.width": 319, "window.height": 7681 })");
    const GameEngine::GameConfig config = GameEngine::LoadProjectGameConfig(m_Root);
    EXPECT_EQ(config.windowWidth, 320u);
    EXPECT_EQ(config.windowHeight, 7680u);
    const fs::path shippedPath = m_Root / "game.config";
    ASSERT_TRUE(GameEngine::SaveGameConfig(shippedPath, config));
    const GameEngine::GameConfig shipped = GameEngine::LoadGameConfig(shippedPath);
    EXPECT_EQ(shipped.windowWidth, 320u);
    EXPECT_EQ(shipped.windowHeight, 7680u);
    Logger::Log::Flush();
    EXPECT_EQ(CountLinesContaining(lines, "not a whole number of pixels from 320 to 7680; the game uses"), 2u);
    EXPECT_NE(FirstLineContaining(lines, "window.width is 319").find("the game uses 320"), std::string::npos);
    EXPECT_NE(FirstLineContaining(lines, "window.height is 7681").find("the game uses 7680"), std::string::npos);
    EXPECT_EQ(CountLinesContaining(lines, "the Player uses"), 0u);

    {
        std::ofstream file(shippedPath, std::ios::binary);
        file << R"({ "window": { "width": 100, "height": 9000 } })";
    }
    const GameEngine::GameConfig handWritten = GameEngine::LoadGameConfig(shippedPath);
    EXPECT_EQ(handWritten.windowWidth, 320u);
    EXPECT_EQ(handWritten.windowHeight, 7680u);
    Logger::Log::Flush();
    EXPECT_EQ(CountLinesContaining(lines, "not a whole number of pixels from 320 to 7680; the Player uses"), 2u);
    EXPECT_NE(FirstLineContaining(lines, "window.width is 100").find("the Player uses 320"), std::string::npos);
    EXPECT_NE(FirstLineContaining(lines, "window.height is 9000").find("the Player uses 7680"), std::string::npos);
}

// The game name from a folder name outside ASCII is UTF-8 on every platform, because game.config is JSON text.
TEST_F(ProjectSettingsFileReaders, AFolderNameOutsideAsciiIsTheGameNameInUtf8AndAGameConfigKeepsIt)
{
    const std::string folderName = "J\xC3\xBCrgen";
    const fs::path projectRoot = m_Root / GameEngine::PathFromUtf8(folderName);
    fs::create_directories(projectRoot);

    const GameEngine::GameConfig config = GameEngine::LoadProjectGameConfig(projectRoot);
    EXPECT_EQ(config.gameName, folderName);

    const fs::path shippedPath = projectRoot / "game.config";
    ASSERT_TRUE(GameEngine::SaveGameConfig(shippedPath, config));
    EXPECT_EQ(GameEngine::LoadGameConfig(shippedPath).gameName, folderName);
}

} // namespace
