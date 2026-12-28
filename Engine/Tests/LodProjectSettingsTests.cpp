// LodProjectSettings — the serialized shape of the project's mesh-LOD selection
// settings, and the chain that carries it into a BUILT GAME.
//
// Two traps are locked here.
//
// The first is the ship chain itself: the settings are authored into
// .Editor/ProjectSettings.json, which never stages into a packaged game, so
// they reach the Player only by being cooked into game.config. A knob that is
// readable, applied by the editor, and absent from EITHER transport is silently
// default in every shipped build. ShipChain* walks all four hops with one
// object: author -> Load -> game.config -> Player apply.
//
// The second is apply totality: the renderer's LOD state is per-RenderServices
// and survives a project switch, so ApplyTo has to write EVERY knob. A version
// that skipped absent keys left the outgoing project's budget standing while
// the settings page reported the incoming project's.
//
// Fixtures are authored as raw JSON text, never by calling the writer under
// test — a fixture produced by the code being tested cannot disprove it.

#include "EngineLogCapture.h"

#include "Engine/Build/GameConfig.h"
#include "Engine/Rendering/LodProjectSettings.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewLodPolicy.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace gr = GameEngine::Rendering;
using GameEngine::GameConfig;
using GameEngine::Engine::Renderer::RenderServices;
using GameEngine::Engine::Renderer::ViewRegistry;

namespace
{

// The warning of an unknown Impostor Match value "medium".
constexpr const char* kMediumPresetWarning = "Project Settings: Impostor Match (rendering.lodFarMatch) is \"medium\". "
                                             "Use \"strict\", \"default\" or \"loose\". Using \"default\".";

class LodProjectSettingsTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Root = std::filesystem::temp_directory_path() /
                 ("ge_lod_ship_" + std::to_string(::testing::UnitTest::GetInstance()
                                                      ->current_test_info()
                                                      ->line()));
        std::filesystem::remove_all(m_Root);
        std::filesystem::create_directories(m_Root);
    }
    void TearDown() override { std::filesystem::remove_all(m_Root); }

    // Authors <root>/.Editor/ProjectSettings.json with a literal "rendering"
    // body, exactly as a hand edit or the settings page would leave it.
    void AuthorProjectSettings(const std::filesystem::path& root, const std::string& renderingBody) const
    {
        const std::filesystem::path dir = root / ".Editor";
        std::filesystem::create_directories(dir);
        std::ofstream file(dir / "ProjectSettings.json");
        ASSERT_TRUE(file.is_open());
        file << "{\n  \"schemaVersion\": 1,\n  \"rendering\": " << renderingBody << "\n}\n";
    }

    std::filesystem::path GameConfigPath() const { return m_Root / "game.config"; }

    std::filesystem::path m_Root;
};

// --- Shape ------------------------------------------------------------------

TEST_F(LodProjectSettingsTest, DefaultsWhenNothingIsPersisted)
{
    const gr::LodProjectSettings settings = gr::LodProjectSettings::Load(m_Root);
    EXPECT_EQ(settings.SelectionMode, gr::LodSelectionMode::Sse);
    EXPECT_FALSE(settings.ErrorBudgetPx.has_value())
        << "an absent key must stay absent, not materialize as 0";
    EXPECT_FALSE(settings.SkinnedBudgetScale.has_value());
    EXPECT_FLOAT_EQ(settings.EffectiveErrorBudgetPx(), gr::kDefaultLodErrorBudgetPx);
    EXPECT_FLOAT_EQ(settings.EffectiveSkinnedBudgetScale(), gr::kDefaultLodSkinnedBudgetScale);
}

TEST_F(LodProjectSettingsTest, LoadsTheNestedRenderingObjectFromTheProjectFile)
{
    AuthorProjectSettings(m_Root, R"({"lodMode": "coverage", "lodErrorBudgetPx": 12.5,
                                      "lodSkinnedBudgetScale": 0.4})");

    const gr::LodProjectSettings settings = gr::LodProjectSettings::Load(m_Root);
    EXPECT_EQ(settings.SelectionMode, gr::LodSelectionMode::Coverage);
    ASSERT_TRUE(settings.ErrorBudgetPx.has_value());
    EXPECT_FLOAT_EQ(*settings.ErrorBudgetPx, 12.5f);
    ASSERT_TRUE(settings.SkinnedBudgetScale.has_value());
    EXPECT_FLOAT_EQ(*settings.SkinnedBudgetScale, 0.4f);
}

TEST_F(LodProjectSettingsTest, AFlatDottedKeyIsNotRead)
{
    // SettingsStore's key helpers are FLAT (a dot is a literal character), so a
    // dotted top-level key is the silent-failure shape: it round-trips through
    // the file and nothing ever reads it.
    const std::filesystem::path dir = m_Root / ".Editor";
    std::filesystem::create_directories(dir);
    std::ofstream file(dir / "ProjectSettings.json");
    file << R"({"rendering.lodMode": "off", "rendering.lodErrorBudgetPx": 42.0})";
    file.close();

    const gr::LodProjectSettings settings = gr::LodProjectSettings::Load(m_Root);
    EXPECT_EQ(settings.SelectionMode, gr::LodSelectionMode::Sse);
    EXPECT_FALSE(settings.ErrorBudgetPx.has_value());
}

TEST_F(LodProjectSettingsTest, OutOfRangeValuesClampAndUnknownModeKeepsTheDefault)
{
    AuthorProjectSettings(m_Root, R"({"lodMode": "nonsense", "lodErrorBudgetPx": 1000.0,
                                      "lodSkinnedBudgetScale": 0.0,
                                      "lodHysteresisBand": 7.5})");

    const gr::LodProjectSettings settings = gr::LodProjectSettings::Load(m_Root);
    EXPECT_EQ(settings.SelectionMode, gr::LodSelectionMode::Sse)
        << "an unreadable mode must not silently select one";
    ASSERT_TRUE(settings.ErrorBudgetPx.has_value());
    EXPECT_FLOAT_EQ(*settings.ErrorBudgetPx, gr::LodProjectSettings::kMaxErrorBudgetPx);
    ASSERT_TRUE(settings.SkinnedBudgetScale.has_value());
    EXPECT_FLOAT_EQ(*settings.SkinnedBudgetScale, gr::LodProjectSettings::kMinSkinnedBudgetScale);
    ASSERT_TRUE(settings.HysteresisBand.has_value());
    EXPECT_FLOAT_EQ(*settings.HysteresisBand, gr::LodProjectSettings::kMaxHysteresisBand);
}

TEST_F(LodProjectSettingsTest, MalformedSettingsFileLoadsDefaultsInsteadOfThrowing)
{
    // A built game has no editor to repair a truncated settings file with, and
    // the cook runs this same Load — a parse failure must not take the whole
    // build or the renderer's LOD state with it.
    const std::filesystem::path dir = m_Root / ".Editor";
    std::filesystem::create_directories(dir);
    std::ofstream file(dir / "ProjectSettings.json");
    file << R"({"rendering": {"lodMode": "off",)";
    file.close();

    const gr::LodProjectSettings settings = gr::LodProjectSettings::Load(m_Root);
    EXPECT_EQ(settings.SelectionMode, gr::LodSelectionMode::Sse);
    EXPECT_FALSE(settings.ErrorBudgetPx.has_value());
}

// The project folder's name holds a Greek and a Hebrew letter, which no single-byte code page holds together. Its
// settings load, and the warning for an unreadable file names the file as UTF-8 text.
TEST_F(LodProjectSettingsTest, AProjectFolderWithLettersOutsideTheCodePageLoadsItsSettings)
{
    const std::filesystem::path project = m_Root / GameEngine::PathFromUtf8("Proj-\xCE\xA9\xD7\x90");
    AuthorProjectSettings(project, R"({"lodMode": "coverage", "lodFarMatch": "loose"})");

    const gr::LodProjectSettings settings = gr::LodProjectSettings::Load(project);
    EXPECT_EQ(settings.SelectionMode, gr::LodSelectionMode::Coverage);
    EXPECT_EQ(settings.FarMatch, std::optional(GameEngine::Engine::Renderer::FarMatchPreset::Loose));

    const std::filesystem::path file = GameEngine::ProjectSettingsFilePath(project);
    std::ofstream(file, std::ios::trunc) << R"({"rendering": {)";
    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        gr::LodProjectSettings::Load(project);
        Logger::Log::Flush();
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "'" + GameEngine::PathToUtf8(file) + "'"), 1u);
}

TEST_F(LodProjectSettingsTest, NoWorkspaceRootIsADefaultLoad)
{
    const gr::LodProjectSettings settings = gr::LodProjectSettings::Load({});
    EXPECT_EQ(settings.SelectionMode, gr::LodSelectionMode::Sse);
}

TEST_F(LodProjectSettingsTest, WriteToLeavesSiblingRenderingKeysAlone)
{
    nlohmann::json rendering = {{"taaRenderScale", 0.75f}};
    gr::LodProjectSettings settings;
    settings.SelectionMode = gr::LodSelectionMode::Off;
    settings.WriteTo(rendering);

    EXPECT_FLOAT_EQ(rendering["taaRenderScale"].get<float>(), 0.75f);
    EXPECT_EQ(rendering["lodMode"].get<std::string>(), "off");
    EXPECT_FALSE(rendering.contains("lodSkinnedBudgetScale"))
        << "an unset optional must not write its key";
}

// --- The ship chain ---------------------------------------------------------

// Every knob this struct owns, at a value distinguishable from the default in
// both directions. The totality assertions below read from this one table, so a
// knob added to the struct without being added here fails to be covered
// loudly rather than silently.
gr::LodProjectSettings ShippedSettings()
{
    gr::LodProjectSettings settings;
    settings.SelectionMode = gr::LodSelectionMode::Coverage;
    settings.ErrorBudgetPx = 27.5f;
    settings.SkinnedBudgetScale = 0.3f;
    settings.GameViewBudget = {true, 200.0f};
    settings.SceneViewBudget = {true, 50.0f};
    settings.CrossfadeDuration = 0.35f;
    settings.HysteresisBand = 0.25f;
    settings.GlobalBias = -0.75f;
    settings.ShadowCasterDetail = 0.5f;
    settings.SizeCullPx = 1.5f;
    return settings;
}

void ExpectRendererMatches(const RenderServices& rs, const gr::LodProjectSettings& expected)
{
    EXPECT_EQ(rs.GetMeshGPURegistry().GetLodSelectionMode(), expected.SelectionMode);
    EXPECT_FLOAT_EQ(rs.GetLODErrorBudgetPx(), expected.EffectiveErrorBudgetPx());
    EXPECT_FLOAT_EQ(rs.GetLODSkinnedBudgetScale(), expected.EffectiveSkinnedBudgetScale());
    const auto game = rs.GetLODViewBudgetOverride(gr::ViewPurpose::Game);
    const auto scene = rs.GetLODViewBudgetOverride(gr::ViewPurpose::EditorScene);
    EXPECT_EQ(game.Enabled, expected.GameViewBudget.Enabled);
    EXPECT_FLOAT_EQ(game.BudgetPercent, expected.GameViewBudget.BudgetPercent);
    EXPECT_EQ(scene.Enabled, expected.SceneViewBudget.Enabled);
    EXPECT_FLOAT_EQ(scene.BudgetPercent, expected.SceneViewBudget.BudgetPercent);
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetCrossfadeDuration(), expected.EffectiveCrossfadeDuration());
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetHysteresisBand(), expected.EffectiveHysteresisBand());
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetGlobalBias(), expected.EffectiveGlobalBias());
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetShadowCasterDetail(), expected.EffectiveShadowCasterDetail());
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetSizeCullPx(), expected.EffectiveSizeCullPx());
}

TEST_F(LodProjectSettingsTest, ShipChainCarriesEveryKnobFromProjectFileToShippedRenderer)
{
    // Hop 1: authored in the project the way the editor leaves it.
    AuthorProjectSettings(m_Root, R"({"lodMode": "coverage", "lodErrorBudgetPx": 27.5,
                                      "lodSkinnedBudgetScale": 0.3,
                                      "lodGameViewBudgetEnabled": true,
                                      "lodGameViewBudgetPercent": 200.0,
                                      "lodSceneViewBudgetEnabled": true,
                                      "lodSceneViewBudgetPercent": 50.0,
                                      "lodCrossfadeDuration": 0.35,
                                      "lodHysteresisBand": 0.25,
                                      "lodGlobalBias": -0.75,
                                      "shadowCasterDetail": 0.5,
                                      "lodSizeCullPx": 1.5})");

    // Hop 2: the cook (BuildPipeline::WriteGameConfig) reads the project file.
    GameConfig cooked;
    cooked.lodSelection = gr::LodProjectSettings::Load(m_Root);
    ASSERT_TRUE(GameEngine::SaveGameConfig(GameConfigPath(), cooked));

    // Hop 3: the shipped game.config, as the Player reads it. Assert on the
    // FILE too — a writer that dropped a key would still round-trip through a
    // reader that shares the omission. Key PRESENCE is asserted before each
    // read: nlohmann's const operator[] only asserts on a missing key in a
    // debug build, so reading blind would make this hop's coverage evaporate
    // under NDEBUG.
    {
        std::ifstream file(GameConfigPath());
        ASSERT_TRUE(file.is_open());
        const nlohmann::json doc = nlohmann::json::parse(file, nullptr, /*allow_exceptions=*/false);
        ASSERT_FALSE(doc.is_discarded()) << "game.config is not readable JSON";
        ASSERT_TRUE(doc.contains("rendering")) << "game.config carries no LOD selection at all";
        const nlohmann::json& rendering = doc["rendering"];
        ASSERT_TRUE(rendering.contains("lodMode"));
        ASSERT_TRUE(rendering.contains("lodErrorBudgetPx"));
        ASSERT_TRUE(rendering.contains("lodSkinnedBudgetScale"));
        ASSERT_TRUE(rendering.contains("lodGameViewBudgetEnabled"));
        ASSERT_TRUE(rendering.contains("lodGameViewBudgetPercent"));
        ASSERT_TRUE(rendering.contains("lodSceneViewBudgetPercent"));
        ASSERT_TRUE(rendering.contains("lodCrossfadeDuration"));
        EXPECT_FLOAT_EQ(rendering["lodCrossfadeDuration"].get<float>(), 0.35f);
        ASSERT_TRUE(rendering.contains("lodHysteresisBand"));
        EXPECT_FLOAT_EQ(rendering["lodHysteresisBand"].get<float>(), 0.25f);
        EXPECT_EQ(rendering["lodMode"].get<std::string>(), "coverage");
        EXPECT_FLOAT_EQ(rendering["lodErrorBudgetPx"].get<float>(), 27.5f);
        EXPECT_FLOAT_EQ(rendering["lodSkinnedBudgetScale"].get<float>(), 0.3f);
        EXPECT_TRUE(rendering["lodGameViewBudgetEnabled"].get<bool>());
        EXPECT_FLOAT_EQ(rendering["lodGameViewBudgetPercent"].get<float>(), 200.0f);
        EXPECT_FLOAT_EQ(rendering["lodSceneViewBudgetPercent"].get<float>(), 50.0f);
        ASSERT_TRUE(rendering.contains("lodGlobalBias"));
        EXPECT_FLOAT_EQ(rendering["lodGlobalBias"].get<float>(), -0.75f);
        ASSERT_TRUE(rendering.contains("shadowCasterDetail"));
        EXPECT_FLOAT_EQ(rendering["shadowCasterDetail"].get<float>(), 0.5f);
        ASSERT_TRUE(rendering.contains("lodSizeCullPx"));
        EXPECT_FLOAT_EQ(rendering["lodSizeCullPx"].get<float>(), 1.5f);
    }

    const GameConfig shipped = GameEngine::LoadGameConfig(GameConfigPath());

    // Hop 4: PlayerApplication::InitRendering.
    RenderServices rs;
    shipped.lodSelection.ApplyTo(rs);
    ExpectRendererMatches(rs, ShippedSettings());
}

TEST_F(LodProjectSettingsTest, AGameConfigWithNoRenderingObjectShipsTheEngineDefaults)
{
    // Older game.config files, and projects that never opened the page. The
    // Player must land on the constructed defaults, not on zeros.
    GameConfig cooked;
    ASSERT_TRUE(GameEngine::SaveGameConfig(GameConfigPath(), cooked));

    const GameConfig shipped = GameEngine::LoadGameConfig(GameConfigPath());
    EXPECT_EQ(shipped.lodSelection.SelectionMode, gr::LodSelectionMode::Sse);
    EXPECT_FALSE(shipped.lodSelection.ErrorBudgetPx.has_value());

    RenderServices rs;
    shipped.lodSelection.ApplyTo(rs);
    EXPECT_FLOAT_EQ(rs.GetLODErrorBudgetPx(), gr::kDefaultLodErrorBudgetPx);
    EXPECT_FLOAT_EQ(rs.GetLODSkinnedBudgetScale(), gr::kDefaultLodSkinnedBudgetScale);
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetCrossfadeDuration(),
                    gr::LodProjectSettings::kDefaultCrossfadeDuration)
        << "a game.config with no rendering object must still ship the crossfade default";
}

TEST_F(LodProjectSettingsTest, ShippedApplyIsTotalOverAPreLoadedRenderer)
{
    // The Player's apply runs against a fresh RenderServices, so a partial
    // apply hides there. Pre-load the renderer with the opposite of everything
    // the shipped config says: any knob the apply skips keeps the wrong value.
    RenderServices rs;
    rs.SetLODErrorBudgetPx(1.0f);
    rs.SetLODSkinnedBudgetScale(gr::LodProjectSettings::kMaxSkinnedBudgetScale);
    rs.GetMeshGPURegistry().SetLodSelectionMode(gr::LodSelectionMode::Off);
    rs.SetLODViewBudgetOverride(gr::ViewPurpose::Game, {true, 33.0f});
    rs.SetLODViewBudgetOverride(gr::ViewPurpose::EditorScene, {true, 333.0f});
    rs.GetViewLodPolicy().SetGlobalBias(gr::LodProjectSettings::kMaxLodGlobalBias);
    rs.GetViewLodPolicy().SetShadowCasterDetail(gr::LodProjectSettings::kMaxShadowCasterDetail);
    rs.GetViewLodPolicy().SetSizeCullPx(gr::LodProjectSettings::kMaxLodSizeCullPx);

    GameConfig cooked;
    cooked.lodSelection = ShippedSettings();
    ASSERT_TRUE(GameEngine::SaveGameConfig(GameConfigPath(), cooked));
    GameEngine::LoadGameConfig(GameConfigPath()).lodSelection.ApplyTo(rs);

    ExpectRendererMatches(rs, ShippedSettings());
}

TEST_F(LodProjectSettingsTest, ShippedApplyOfAnAbsentKeyOverwritesAStandingValue)
{
    // The same totality contract for the ABSENT direction: a config that stores
    // no budget must push the engine default, not leave whatever was standing.
    RenderServices rs;
    rs.SetLODErrorBudgetPx(30.0f);
    rs.SetLODSkinnedBudgetScale(0.1f);
    rs.SetLODViewBudgetOverride(gr::ViewPurpose::Game, {true, 200.0f});
    rs.GetViewLodPolicy().SetCrossfadeDuration(1.5f);
    rs.GetViewLodPolicy().SetHysteresisBand(0.4f);
    rs.GetViewLodPolicy().SetGlobalBias(1.0f);
    rs.GetViewLodPolicy().SetShadowCasterDetail(0.5f);
    rs.GetViewLodPolicy().SetSizeCullPx(2.0f);

    GameConfig cooked;
    cooked.lodSelection.SelectionMode = gr::LodSelectionMode::Off;
    ASSERT_TRUE(GameEngine::SaveGameConfig(GameConfigPath(), cooked));
    GameEngine::LoadGameConfig(GameConfigPath()).lodSelection.ApplyTo(rs);

    EXPECT_EQ(rs.GetMeshGPURegistry().GetLodSelectionMode(), gr::LodSelectionMode::Off);
    EXPECT_FLOAT_EQ(rs.GetLODErrorBudgetPx(), gr::kDefaultLodErrorBudgetPx);
    EXPECT_FLOAT_EQ(rs.GetLODSkinnedBudgetScale(), gr::kDefaultLodSkinnedBudgetScale);
    EXPECT_FALSE(rs.GetLODViewBudgetOverride(gr::ViewPurpose::Game).Enabled)
        << "a standing override must not survive a config that stores none";
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetCrossfadeDuration(),
                    gr::LodProjectSettings::kDefaultCrossfadeDuration)
        << "a standing crossfade must not survive a config that stores none";
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetHysteresisBand(), gr::LodProjectSettings::kDefaultHysteresisBand)
        << "a standing hysteresis band must not survive a config that stores none";
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetGlobalBias(), gr::LodProjectSettings::kDefaultLodGlobalBias);
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetShadowCasterDetail(),
                    gr::LodProjectSettings::kDefaultShadowCasterDetail);
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetSizeCullPx(), gr::LodProjectSettings::kDefaultLodSizeCullPx);
}

// The shipped crossfade default is ON at 0.25 s. Pinned as a literal so a
// revert to off reds here rather than silently changing what every project
// renders, and pinned in all three places the value can be read: the constant,
// a settings object with no key, and a freshly constructed renderer. If the
// renderer's own initializer ever drifts from the constant, applying an absent
// key to a fresh renderer would change its duration.
TEST(RenderServicesLodKnobs, CrossfadeShipsOnByDefault)
{
    EXPECT_FLOAT_EQ(gr::LodProjectSettings::kDefaultCrossfadeDuration, 0.25f);
    EXPECT_FLOAT_EQ(gr::LodProjectSettings{}.EffectiveCrossfadeDuration(),
                    gr::LodProjectSettings::kDefaultCrossfadeDuration);
    RenderServices rs;
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetCrossfadeDuration(),
                    gr::LodProjectSettings::kDefaultCrossfadeDuration)
        << "a fresh renderer must construct at the settings default";
}

// The runtime setter is the set_lod IPC path, which bypasses the settings
// loader's ReadClampedNumber — it must enforce the same [0, 1] domain itself,
// and map NaN to off (the crossfade-setter convention).
TEST(RenderServicesLodKnobs, HysteresisBandSetterClampsToTheSettingsDomain)
{
    RenderServices rs;
    rs.GetViewLodPolicy().SetHysteresisBand(0.4f);
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetHysteresisBand(), 0.4f);
    rs.GetViewLodPolicy().SetHysteresisBand(1.7f);
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetHysteresisBand(), gr::LodProjectSettings::kMaxHysteresisBand);
    rs.GetViewLodPolicy().SetHysteresisBand(-0.5f);
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetHysteresisBand(), 0.0f);
    rs.GetViewLodPolicy().SetHysteresisBand(std::numeric_limits<float>::quiet_NaN());
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetHysteresisBand(), 0.0f);
}

// --- The global bias, the shadow caster detail and the size cull ------------

// A perspective camera at the world origin whose focal term is projScaleY.
gr::CameraData MakeLodCamera(float projScaleY)
{
    gr::CameraData camera{};
    camera.proj[1][1] = projScaleY;
    camera.proj[2][3] = 1.0f;
    GameEngine::Engine::Renderer::SetCameraEye(camera, GameEngine::Mathematics::WorldPosition{0.0, 0.0, 0.0});
    return camera;
}

TEST_F(LodProjectSettingsTest, TheSelectionKnobsRoundTripAndClampOnRead)
{
    const gr::LodProjectSettings absent = gr::LodProjectSettings::Load(m_Root);
    EXPECT_FALSE(absent.GlobalBias.has_value());
    EXPECT_FALSE(absent.ShadowCasterDetail.has_value());
    EXPECT_FALSE(absent.SizeCullPx.has_value());
    EXPECT_FALSE(absent.DensityBudget.has_value());
    EXPECT_FLOAT_EQ(absent.EffectiveDensityBudget(), gr::LodProjectSettings::kDefaultLodDensityBudget);

    nlohmann::json rendering = nlohmann::json::object();
    gr::LodProjectSettings settings;
    settings.GlobalBias = 1.25f;
    settings.ShadowCasterDetail = 0.6f;
    settings.SizeCullPx = 2.5f;
    settings.DensityBudget = 0.5f;
    settings.WriteTo(rendering);
    EXPECT_FLOAT_EQ(rendering["lodDensityBudget"].get<float>(), 0.5f);
    const gr::LodProjectSettings reloaded = gr::LodProjectSettings::ReadFrom(rendering, {});
    ASSERT_TRUE(reloaded.GlobalBias.has_value());
    EXPECT_FLOAT_EQ(*reloaded.GlobalBias, 1.25f);
    ASSERT_TRUE(reloaded.ShadowCasterDetail.has_value());
    EXPECT_FLOAT_EQ(*reloaded.ShadowCasterDetail, 0.6f);
    ASSERT_TRUE(reloaded.SizeCullPx.has_value());
    EXPECT_FLOAT_EQ(*reloaded.SizeCullPx, 2.5f);
    ASSERT_TRUE(reloaded.DensityBudget.has_value());
    EXPECT_FLOAT_EQ(*reloaded.DensityBudget, 0.5f);

    AuthorProjectSettings(m_Root, R"({"lodGlobalBias": -9.0, "shadowCasterDetail": 0.0,
                                      "lodSizeCullPx": 500.0, "lodDensityBudget": 50.0})");
    const gr::LodProjectSettings clamped = gr::LodProjectSettings::Load(m_Root);
    EXPECT_FLOAT_EQ(clamped.EffectiveGlobalBias(), gr::LodProjectSettings::kMinLodGlobalBias);
    EXPECT_FLOAT_EQ(clamped.EffectiveShadowCasterDetail(), gr::LodProjectSettings::kMinShadowCasterDetail);
    EXPECT_FLOAT_EQ(clamped.EffectiveSizeCullPx(), gr::LodProjectSettings::kMaxLodSizeCullPx);
    EXPECT_FLOAT_EQ(clamped.EffectiveDensityBudget(), gr::LodProjectSettings::kMaxLodDensityBudget);

    RenderServices rs;
    clamped.ApplyTo(rs);
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetDensityBudget(), gr::LodProjectSettings::kMaxLodDensityBudget);
}

// Each preset writes its token, reads back, loads from a project file and reaches the policy; the apply is total, so a
// project with no key takes the outgoing project's preset away.
TEST_F(LodProjectSettingsTest, TheImpostorMatchPresetRoundTrips)
{
    using GameEngine::Engine::Renderer::FarMatchPreset;
    const std::pair<FarMatchPreset, const char*> presets[] = {
        {FarMatchPreset::Strict, "strict"}, {FarMatchPreset::Default, "default"}, {FarMatchPreset::Loose, "loose"}};
    for (const auto& [preset, token] : presets)
    {
        gr::LodProjectSettings settings;
        settings.FarMatch = preset;
        nlohmann::json rendering = nlohmann::json::object();
        settings.WriteTo(rendering);
        EXPECT_EQ(rendering[gr::LodProjectSettings::kFarMatchKey], token);
        EXPECT_EQ(gr::LodProjectSettings::ReadFrom(rendering, {}).FarMatch, std::optional(preset)) << token;
    }

    AuthorProjectSettings(m_Root, R"({"lodFarMatch": "loose"})");
    RenderServices rs;
    gr::LodProjectSettings::Load(m_Root).ApplyTo(rs);
    EXPECT_EQ(rs.GetViewLodPolicy().GetFarMatchPreset(), FarMatchPreset::Loose);

    std::filesystem::remove_all(m_Root / ".Editor");
    gr::LodProjectSettings::Load(m_Root).ApplyTo(rs);
    EXPECT_EQ(rs.GetViewLodPolicy().GetFarMatchPreset(), FarMatchPreset::Default)
        << "a project with no preset kept the outgoing project's";
}

// No key, a token that is not a preset and a value of another type all read as absent: the preset in effect is
// Default, and nothing writes the key back.
TEST_F(LodProjectSettingsTest, AnAbsentPresetReadsDefault)
{
    using GameEngine::Engine::Renderer::FarMatchPreset;
    for (const char* body : {R"({})", R"({"lodFarMatch": "medium"})", R"({"lodFarMatch": 2})"})
    {
        AuthorProjectSettings(m_Root, body);
        const gr::LodProjectSettings settings = gr::LodProjectSettings::Load(m_Root);
        EXPECT_FALSE(settings.FarMatch.has_value()) << body;
        EXPECT_EQ(settings.EffectiveFarMatch(), FarMatchPreset::Default) << body;
        nlohmann::json rendering = nlohmann::json::object();
        settings.WriteTo(rendering);
        EXPECT_FALSE(rendering.contains(gr::LodProjectSettings::kFarMatchKey)) << body;
    }
    EXPECT_EQ(GameEngine::Engine::Renderer::ViewLodPolicy{}.GetFarMatchPreset(), FarMatchPreset::Default);
}

// The settings page reads the file once for each row: twelve reads of one unknown value log one line, and only a read
// that finds another value logs again.
TEST_F(LodProjectSettingsTest, AnUnknownPresetWarnsOncePerValueInTheFile)
{
    constexpr int kPageReads = 12;
    AuthorProjectSettings(m_Root, R"({})");
    gr::LodProjectSettings::Load(m_Root);

    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        AuthorProjectSettings(m_Root, R"({"lodFarMatch": "medium"})");
        for (int read = 0; read < kPageReads; ++read)
            gr::LodProjectSettings::Load(m_Root);
        AuthorProjectSettings(m_Root, R"({"lodFarMatch": "strict"})");
        gr::LodProjectSettings::Load(m_Root);
        AuthorProjectSettings(m_Root, R"({"lodFarMatch": "medium"})");
        gr::LodProjectSettings::Load(m_Root);
        gr::LodProjectSettings::Load(m_Root);
        Logger::Log::Flush();
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, kMediumPresetWarning), 2u)
        << "one line for the first value and one after the file changed";
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "lodFarMatch"), 2u);
}

// One process that reads two projects with the same unknown value logs one line for each project.
TEST_F(LodProjectSettingsTest, AnUnknownPresetWarnsOncePerProject)
{
    const std::filesystem::path otherRoot = m_Root / "other";
    AuthorProjectSettings(m_Root, R"({})");
    gr::LodProjectSettings::Load(m_Root);

    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        AuthorProjectSettings(m_Root, R"({"lodFarMatch": "medium"})");
        AuthorProjectSettings(otherRoot, R"({"lodFarMatch": "medium"})");
        gr::LodProjectSettings::Load(m_Root);
        gr::LodProjectSettings::Load(m_Root);
        gr::LodProjectSettings::Load(otherRoot);
        gr::LodProjectSettings::Load(otherRoot);
        Logger::Log::Flush();
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, kMediumPresetWarning), 2u)
        << "the second project's value was read as the first project's";
}

// The defaults are today's selection: no bias, casters at the camera's level, no size cull.
// A shadow slice at the default caster detail selects with exactly the global bias.
TEST(ViewLodPolicy, TheDefaultsLeaveEverySliceAsItSelectedBefore)
{
    const gr::CameraData camera = MakeLodCamera(1.5f);
    const GameEngine::Engine::Renderer::ViewLodPolicy policy;
    EXPECT_EQ(policy.ShadowLodBias(), 0.0f);
    const auto cameraSlice = policy.CameraSlice(camera, ViewRegistry::kAutomaticLod, {0.02f, 0.01f}, 900u, true);
    EXPECT_EQ(cameraSlice.lodBiasGlobal, 0.0f);
    EXPECT_EQ(cameraSlice.smallCullCoverage, 0.0f);
    EXPECT_FLOAT_EQ(cameraSlice.projection.ScaleY, 1.5f);
    EXPECT_FLOAT_EQ(cameraSlice.crossfadeDuration, gr::LodProjectSettings::kDefaultCrossfadeDuration);
    EXPECT_EQ(cameraSlice.lodHysteresisBand, 0.0f);
    const auto shadowSlice = policy.ShadowSlice(camera, ViewRegistry::kAutomaticLod, {0.02f, 0.01f}, 900u, 2u, 0.1f);
    EXPECT_EQ(shadowSlice.lodBiasGlobal, 0.0f);
    EXPECT_FLOAT_EQ(shadowSlice.sseThresholdToCoverage, 0.02f);
    EXPECT_FLOAT_EQ(shadowSlice.sseThresholdToCoverageTight, 0.01f);
    EXPECT_EQ(cameraSlice.densityToCoverage, 0.0f) << "a view that spends no density budget has no factor";
    EXPECT_EQ(shadowSlice.densityToRadius, 0.0f);
}

// One definition of the coverage terms for each view kind. A perspective camera keeps
// coverage = radius * |proj[1][1]| / distance bit for bit, and its shadow slices select from the
// same terms. An orthographic camera divides by 1, and an editor 2D view selects LOD0.
TEST(ViewLodPolicy, TheProjectionTermsFollowTheCamerasProjection)
{
    using GameEngine::Engine::Renderer::ViewLodPolicy;
    const ViewLodPolicy policy;
    gr::CameraData perspective{};
    perspective.proj = GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0471976f, 1.5f, 0.1f, 500.0f);
    GameEngine::Engine::Renderer::SetCameraEye(perspective, GameEngine::Mathematics::WorldPosition{0.0, 0.0, 0.0});
    const gr::LodProjection perspectiveTerms = ViewLodPolicy::Projection(perspective);
    EXPECT_EQ(perspectiveTerms.ScaleY, std::abs(perspective.proj[1][1]));
    EXPECT_EQ(perspectiveTerms.ClipWPerDistance, 1.0f);
    EXPECT_EQ(perspectiveTerms.ClipWConstant, 0.0f);
    for (const float distance : {0.0f, 0.37f, 12.5f, 3071.0f})
        EXPECT_EQ(perspectiveTerms.Coverage(2.25f, distance),
                  2.25f * std::abs(perspective.proj[1][1]) / std::max(distance, 1e-4f));
    const auto shadowSlice = policy.ShadowSlice(perspective, ViewRegistry::kAutomaticLod, {}, 900u, 1u, 0.1f);
    EXPECT_EQ(shadowSlice.projection.ScaleY, perspectiveTerms.ScaleY);
    EXPECT_EQ(shadowSlice.projection.ClipWPerDistance, 1.0f);
    EXPECT_EQ(shadowSlice.projection.ClipWConstant, 0.0f);

    gr::CameraData orthographic{};
    orthographic.proj = GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ(-30.0f, 30.0f, -20.0f, 20.0f, 0.1f, 500.0f);
    const gr::LodProjection orthographicTerms = ViewLodPolicy::Projection(orthographic);
    EXPECT_FLOAT_EQ(orthographicTerms.ScaleY, 2.0f / 40.0f);
    EXPECT_EQ(orthographicTerms.ClipWPerDistance, 0.0f);
    EXPECT_EQ(orthographicTerms.ClipWConstant, 1.0f);
    EXPECT_EQ(orthographicTerms.Coverage(2.0f, 3.0f), orthographicTerms.Coverage(2.0f, 3000.0f));

    gr::CameraData editor2D = orthographic;
    editor2D.cameraPos.w = 1.0f;
    EXPECT_EQ(ViewLodPolicy::Projection(editor2D).ScaleY, 0.0f) << "an editor 2D view selects LOD0";
}

// A retained cascade selects with the eye and the projection terms it froze, so the cascade of an
// orthographic camera keeps dividing by 1 while the live camera moves.
TEST(ViewLodPolicy, AFrozenCascadeSelectsWithTheProjectionItFroze)
{
    using GameEngine::Engine::Renderer::ViewLodPolicy;
    gr::CameraData orthographic{};
    orthographic.proj = GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ(-10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 500.0f);
    const gr::LodProjection frozen = ViewLodPolicy::Projection(orthographic);
    gr::GPUDrawStreamBuilder::ViewLODParams slice{};
    ViewLodPolicy::UseFrozenCascadeEye(slice, GameEngine::Mathematics::Vector3{3.0f, 4.0f, -5.0f},
                                       GameEngine::Mathematics::Vector3Int{0, 0, 0}, frozen);
    EXPECT_EQ(slice.cameraPos.x, 3.0f);
    EXPECT_EQ(slice.cameraPos.z, -5.0f);
    EXPECT_EQ(slice.projection.ScaleY, frozen.ScaleY);
    EXPECT_EQ(slice.projection.ClipWPerDistance, 0.0f);
    EXPECT_EQ(slice.projection.ClipWConstant, 1.0f);
}

// The density budget reaches every slice that selects from the camera as its pixel factor,
// 2 / (H * sqrt(budget)). Only cascades 1 and up take the texel factor, texel / sqrt(budget).
TEST(ViewLodPolicy, TheDensityBudgetReachesTheCameraAndTheFarCascades)
{
    const gr::CameraData camera = MakeLodCamera(1.0f);
    const GameEngine::Engine::Renderer::ViewLodPolicy policy;
    GameEngine::Engine::Renderer::ViewSseScales sse{};
    sse.DensityBudget = 0.25f;
    const float pixelFactor = 2.0f / (800.0f * 0.5f);

    EXPECT_FLOAT_EQ(policy.CameraSlice(camera, ViewRegistry::kAutomaticLod, sse, 800u, true).densityToCoverage,
                    pixelFactor);
    EXPECT_FLOAT_EQ(policy.CameraSlice(camera, ViewRegistry::kAutomaticLod, sse, 0u, true).densityToCoverage,
                    2.0f / (static_cast<float>(gr::kLodSseFallbackViewportH) * 0.5f))
        << "before the first world pass the budget converts at the fallback height";
    for (const uint8_t cascade : {uint8_t{0u}, uint8_t{1u}, uint8_t{3u}})
    {
        const auto slice = policy.ShadowSlice(camera, ViewRegistry::kAutomaticLod, sse, 800u, cascade, 0.1f);
        EXPECT_FLOAT_EQ(slice.densityToCoverage, pixelFactor) << "cascade " << int(cascade);
        EXPECT_FLOAT_EQ(slice.densityToRadius, cascade == 0u ? 0.0f : 0.1f / 0.5f) << "cascade " << int(cascade);
    }
    EXPECT_EQ(policy.ShadowSlice(camera, ViewRegistry::kAutomaticLod, sse, 800u, 2u, 0.0f).densityToRadius, 0.0f)
        << "a spot or area slice has no texel size";
}

// The pixel budget is the detail dial: twice the budget halves the triangles per pixel, and a
// budget of 0 (keep detail) turns the density budget off. The setter clamps like the others.
TEST(ViewLodPolicy, ThePixelBudgetScalesTheDensityBudget)
{
    GameEngine::Engine::Renderer::ViewLodPolicy policy;
    EXPECT_FLOAT_EQ(policy.GetDensityBudget(), gr::LodProjectSettings::kDefaultLodDensityBudget);
    policy.SetDensityBudget(0.5f);
    EXPECT_FLOAT_EQ(policy.EffectiveDensityBudget(gr::kDefaultLodErrorBudgetPx), 0.5f);
    EXPECT_FLOAT_EQ(policy.EffectiveDensityBudget(2.0f * gr::kDefaultLodErrorBudgetPx), 0.25f);
    EXPECT_FLOAT_EQ(policy.EffectiveDensityBudget(0.5f * gr::kDefaultLodErrorBudgetPx), 1.0f);
    EXPECT_EQ(policy.EffectiveDensityBudget(0.0f), 0.0f);
    policy.SetDensityBudget(0.0f);
    EXPECT_EQ(policy.EffectiveDensityBudget(gr::kDefaultLodErrorBudgetPx), 0.0f);

    policy.SetDensityBudget(99.0f);
    EXPECT_FLOAT_EQ(policy.GetDensityBudget(), gr::LodProjectSettings::kMaxLodDensityBudget);
    policy.SetDensityBudget(std::numeric_limits<float>::quiet_NaN());
    EXPECT_FLOAT_EQ(policy.GetDensityBudget(), gr::LodProjectSettings::kDefaultLodDensityBudget);
}

// The size cull is a width in render-target pixels: a sphere px wide has the scatter coverage
// px / viewportHeight. Shadow slices never take the cull, the crossfade or the band.
TEST(ViewLodPolicy, TheKnobsReachTheirSlicesOnly)
{
    const gr::CameraData camera = MakeLodCamera(1.0f);
    GameEngine::Engine::Renderer::ViewLodPolicy policy;
    policy.SetGlobalBias(-0.5f);
    policy.SetShadowCasterDetail(0.5f);
    policy.SetSizeCullPx(2.0f);
    policy.SetHysteresisBand(0.25f);

    const auto cameraSlice = policy.CameraSlice(camera, ViewRegistry::kAutomaticLod, {}, 800u, true);
    EXPECT_FLOAT_EQ(cameraSlice.lodBiasGlobal, -0.5f);
    EXPECT_FLOAT_EQ(cameraSlice.smallCullCoverage, 2.0f / 800.0f);
    EXPECT_FLOAT_EQ(cameraSlice.lodHysteresisBand, 0.25f);
    EXPECT_EQ(policy.CameraSlice(camera, ViewRegistry::kAutomaticLod, {}, 800u, false).lodHysteresisBand, 0.0f);
    EXPECT_EQ(policy.CameraSlice(camera, ViewRegistry::kAutomaticLod, {}, 0u, true).smallCullCoverage, 0.0f)
        << "before the first world pass the view has no height, and the cull stays off";

    const auto shadowSlice = policy.ShadowSlice(camera, ViewRegistry::kAutomaticLod, {}, 800u, 0u, 0.0f);
    EXPECT_FLOAT_EQ(shadowSlice.lodBiasGlobal, -1.5f) << "the global bias plus log2(0.5)";
    EXPECT_FLOAT_EQ(policy.ShadowLodBias(), -1.5f);
    EXPECT_EQ(shadowSlice.smallCullCoverage, 0.0f);
    EXPECT_EQ(shadowSlice.crossfadeDuration, 0.0f);
    EXPECT_EQ(shadowSlice.lodHysteresisBand, 0.0f);
}

// The policy's setters, which set_lod calls, clamp to the persisted ranges, and a project apply
// replaces what they wrote.
TEST(ViewLodPolicy, TheSettersClampAndAProjectApplyReplacesThem)
{
    RenderServices rs;
    gr::LodProjectSettings settings;
    settings.GlobalBias = 0.5f;
    settings.ShadowCasterDetail = 0.75f;
    settings.SizeCullPx = 1.0f;
    settings.ApplyTo(rs);
    GameEngine::Engine::Renderer::ViewLodPolicy& policy = rs.GetViewLodPolicy();
    EXPECT_FLOAT_EQ(policy.GetGlobalBias(), 0.5f);

    policy.SetGlobalBias(-1.0f);
    policy.SetShadowCasterDetail(0.25f);
    policy.SetSizeCullPx(3.0f);
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetGlobalBias(), -1.0f);
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().ShadowLodBias(), -3.0f);
    EXPECT_FLOAT_EQ(rs.GetViewLodPolicy().GetSizeCullPx(), 3.0f);

    policy.SetGlobalBias(9.0f);
    policy.SetShadowCasterDetail(2.0f);
    policy.SetSizeCullPx(std::numeric_limits<float>::quiet_NaN());
    EXPECT_FLOAT_EQ(policy.GetGlobalBias(), gr::LodProjectSettings::kMaxLodGlobalBias);
    EXPECT_FLOAT_EQ(policy.GetShadowCasterDetail(), gr::LodProjectSettings::kMaxShadowCasterDetail);
    EXPECT_FLOAT_EQ(policy.GetSizeCullPx(), gr::LodProjectSettings::kDefaultLodSizeCullPx);

    settings.ApplyTo(rs);
    EXPECT_FLOAT_EQ(policy.GetGlobalBias(), 0.5f) << "a project apply replaces a debug-port value";
}

// --- The editor's project switch, unchanged by the move ---------------------

TEST_F(LodProjectSettingsTest, SwitchingToAProjectWithNoLodKeysDropsThePreviousProjectsValues)
{
    const std::filesystem::path projectA = m_Root / "A";
    const std::filesystem::path projectB = m_Root / "B";
    std::filesystem::create_directories(projectA);
    std::filesystem::create_directories(projectB);
    AuthorProjectSettings(projectA, R"({"lodMode": "off", "lodErrorBudgetPx": 30.0,
                                        "lodSkinnedBudgetScale": 0.1})");
    AuthorProjectSettings(projectB, R"({})");

    RenderServices rs;
    gr::LodProjectSettings::Load(projectA).ApplyTo(rs);
    ASSERT_EQ(rs.GetMeshGPURegistry().GetLodSelectionMode(), gr::LodSelectionMode::Off);
    ASSERT_FLOAT_EQ(rs.GetLODErrorBudgetPx(), 30.0f);
    ASSERT_FLOAT_EQ(rs.GetLODSkinnedBudgetScale(), 0.1f);

    // The switch EditorApplication::SetProjectFolder performs. Project B never
    // opened the page, so its settings page shows the engine defaults -- the
    // renderer must show them too. Skipping absent keys here is the defect:
    // the mode would follow B while the budget stayed on A's 30px.
    gr::LodProjectSettings::Load(projectB).ApplyTo(rs);
    EXPECT_EQ(rs.GetMeshGPURegistry().GetLodSelectionMode(), gr::LodSelectionMode::Sse);
    EXPECT_FLOAT_EQ(rs.GetLODErrorBudgetPx(), gr::kDefaultLodErrorBudgetPx);
    EXPECT_FLOAT_EQ(rs.GetLODSkinnedBudgetScale(), gr::kDefaultLodSkinnedBudgetScale);
}

TEST_F(LodProjectSettingsTest, SwitchingBetweenTwoConfiguredProjectsTakesTheIncomingValues)
{
    const std::filesystem::path projectA = m_Root / "A";
    const std::filesystem::path projectB = m_Root / "B";
    std::filesystem::create_directories(projectA);
    std::filesystem::create_directories(projectB);
    AuthorProjectSettings(projectA, R"({"lodMode": "coverage", "lodErrorBudgetPx": 30.0})");
    AuthorProjectSettings(projectB, R"({"lodMode": "off", "lodSkinnedBudgetScale": 0.5})");

    RenderServices rs;
    gr::LodProjectSettings::Load(projectA).ApplyTo(rs);
    gr::LodProjectSettings::Load(projectB).ApplyTo(rs);

    EXPECT_EQ(rs.GetMeshGPURegistry().GetLodSelectionMode(), gr::LodSelectionMode::Off);
    EXPECT_FLOAT_EQ(rs.GetLODSkinnedBudgetScale(), 0.5f);
    EXPECT_FLOAT_EQ(rs.GetLODErrorBudgetPx(), gr::kDefaultLodErrorBudgetPx)
        << "B leaves the budget key absent, so A's 30px must not survive the switch";
}


// --- Per-view-class budget overrides ----------------------------------------

TEST_F(LodProjectSettingsTest, ViewClassOverridesDefaultToDisabledAtFullBudget)
{
    const gr::LodProjectSettings settings = gr::LodProjectSettings::Load(m_Root);
    EXPECT_FALSE(settings.GameViewBudget.Enabled);
    EXPECT_FALSE(settings.SceneViewBudget.Enabled);
    EXPECT_FLOAT_EQ(settings.GameViewBudget.BudgetPercent, gr::kDefaultLodBudgetPercent);
    EXPECT_FLOAT_EQ(settings.SceneViewBudget.BudgetPercent, gr::kDefaultLodBudgetPercent);
}

TEST_F(LodProjectSettingsTest, ViewClassOverridesRoundTripThroughWriteToAndReadFrom)
{
    nlohmann::json rendering = nlohmann::json::object();
    gr::LodProjectSettings settings;
    settings.GameViewBudget = {true, 200.0f};
    settings.SceneViewBudget = {true, 50.0f};
    settings.WriteTo(rendering);

    ASSERT_TRUE(rendering.contains("lodGameViewBudgetEnabled"));
    ASSERT_TRUE(rendering.contains("lodGameViewBudgetPercent"));
    ASSERT_TRUE(rendering.contains("lodSceneViewBudgetPercent"));
    EXPECT_TRUE(rendering["lodGameViewBudgetEnabled"].get<bool>());
    EXPECT_FLOAT_EQ(rendering["lodGameViewBudgetPercent"].get<float>(), 200.0f);
    EXPECT_FLOAT_EQ(rendering["lodSceneViewBudgetPercent"].get<float>(), 50.0f);

    const gr::LodProjectSettings reloaded = gr::LodProjectSettings::ReadFrom(rendering, {});
    EXPECT_TRUE(reloaded.GameViewBudget.Enabled);
    EXPECT_FLOAT_EQ(reloaded.GameViewBudget.BudgetPercent, 200.0f);
    EXPECT_TRUE(reloaded.SceneViewBudget.Enabled);
    EXPECT_FLOAT_EQ(reloaded.SceneViewBudget.BudgetPercent, 50.0f);
}

TEST_F(LodProjectSettingsTest, ADisabledOverrideErasesItsKeysFromTheRenderingObject)
{
    // The object already carries the keys, as a file saved while enabled would.
    nlohmann::json rendering = {{"lodGameViewBudgetEnabled", true},
                                {"lodGameViewBudgetPercent", 200.0f}};
    gr::LodProjectSettings settings;
    settings.GameViewBudget = {false, 200.0f};
    settings.WriteTo(rendering);

    // Same contract as the unset optionals: disabling ERASES the pair rather
    // than storing "false", so the file never accumulates dead settings.
    EXPECT_FALSE(rendering.contains("lodGameViewBudgetEnabled"));
    EXPECT_FALSE(rendering.contains("lodGameViewBudgetPercent"));
}

TEST_F(LodProjectSettingsTest, OutOfRangePercentClampsOnRead)
{
    const nlohmann::json rendering = {{"lodGameViewBudgetEnabled", true},
                                      {"lodGameViewBudgetPercent", 100000.0f},
                                      {"lodSceneViewBudgetEnabled", true},
                                      {"lodSceneViewBudgetPercent", 0.001f}};
    const gr::LodProjectSettings settings = gr::LodProjectSettings::ReadFrom(rendering, {});
    EXPECT_FLOAT_EQ(settings.GameViewBudget.BudgetPercent,
                    gr::LodProjectSettings::kMaxBudgetPercent);
    EXPECT_FLOAT_EQ(settings.SceneViewBudget.BudgetPercent,
                    gr::LodProjectSettings::kMinBudgetPercent);
}

TEST_F(LodProjectSettingsTest, ApplyToPushesEachClassToItsOwnViewPurpose)
{
    gr::LodProjectSettings settings;
    settings.GameViewBudget = {true, 200.0f};
    settings.SceneViewBudget = {true, 50.0f};

    RenderServices rs;
    settings.ApplyTo(rs);

    // MUTATION THAT MUST FAIL THIS: push both classes to one purpose, and the
    // two expectations below cannot both hold.
    const auto game = rs.GetLODViewBudgetOverride(gr::ViewPurpose::Game);
    const auto scene = rs.GetLODViewBudgetOverride(gr::ViewPurpose::EditorScene);
    EXPECT_TRUE(game.Enabled);
    EXPECT_FLOAT_EQ(game.BudgetPercent, 200.0f);
    EXPECT_TRUE(scene.Enabled);
    EXPECT_FLOAT_EQ(scene.BudgetPercent, 50.0f);
}

TEST_F(LodProjectSettingsTest, SwitchingToAProjectWithNoOverridesClearsThePreviousOnes)
{
    const std::filesystem::path projectA = m_Root / "A";
    const std::filesystem::path projectB = m_Root / "B";
    AuthorProjectSettings(projectA,
                          "{ \"lodGameViewBudgetEnabled\": true, \"lodGameViewBudgetPercent\": 400.0 }");
    AuthorProjectSettings(projectB, "{ }");

    RenderServices rs;
    gr::LodProjectSettings::Load(projectA).ApplyTo(rs);
    ASSERT_TRUE(rs.GetLODViewBudgetOverride(gr::ViewPurpose::Game).Enabled);

    // ApplyTo must stay TOTAL: project B never enabled an override, so A's
    // must not stay standing behind B's settings page reporting "off".
    gr::LodProjectSettings::Load(projectB).ApplyTo(rs);
    EXPECT_FALSE(rs.GetLODViewBudgetOverride(gr::ViewPurpose::Game).Enabled);
}

} // namespace
