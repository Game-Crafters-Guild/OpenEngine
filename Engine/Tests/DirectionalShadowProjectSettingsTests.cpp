// The project settings of the sun's shadow map: their keys, and the way from the project's settings file through an
// export's game.config to the renderer of a built game.

#include "Engine/Build/GameConfig.h"
#include "Engine/Rendering/DirectionalShadowProjectSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace
{

namespace fs = std::filesystem;
namespace er = GameEngine::Engine::Renderer;
namespace gr = GameEngine::Rendering;
using gr::DirectionalShadowProjectSettings;

class DirectionalShadowProjectSettingsTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Root = fs::temp_directory_path() /
                 ("ge_sun_shadow_" + std::to_string(::testing::UnitTest::GetInstance()->current_test_info()->line()));
        fs::remove_all(m_Root);
        fs::create_directories(m_Root);
    }
    void TearDown() override { fs::remove_all(m_Root); }

    // Writes <root>/.Editor/ProjectSettings.json with a literal "rendering" object, as the settings page leaves it.
    void AuthorProjectSettings(const std::string& renderingBody) const
    {
        fs::create_directories(m_Root / ".Editor");
        std::ofstream file(m_Root / ".Editor" / "ProjectSettings.json");
        ASSERT_TRUE(file.is_open());
        file << "{\n  \"schemaVersion\": 1,\n  \"rendering\": " << renderingBody << "\n}\n";
    }

    // The export's two steps: BuildPipeline::WriteGameConfig reads the project and writes game.config.
    fs::path Export() const
    {
        const fs::path configPath = m_Root / "game.config";
        EXPECT_TRUE(GameEngine::SaveGameConfig(configPath, GameEngine::LoadProjectGameConfig(m_Root)));
        return configPath;
    }

    static nlohmann::json ShippedRendering(const fs::path& configPath)
    {
        std::ifstream file(configPath);
        const nlohmann::json doc = nlohmann::json::parse(file, nullptr, /*allow_exceptions=*/false);
        EXPECT_FALSE(doc.is_discarded()) << "game.config is not readable JSON";
        const auto rendering = doc.find("rendering");
        return rendering != doc.end() ? *rendering : nlohmann::json::object();
    }

    fs::path m_Root;
};

TEST(DirectionalShadowProjectSettings, ReadsEachStepAndTheNearestStepOfAnyOtherSize)
{
    for (const uint32_t step : DirectionalShadowProjectSettings::kResolutionSteps)
        EXPECT_EQ(DirectionalShadowProjectSettings::NearestResolutionStep(step), step);
    EXPECT_EQ(DirectionalShadowProjectSettings::NearestResolutionStep(0u), 1024u);
    EXPECT_EQ(DirectionalShadowProjectSettings::NearestResolutionStep(5000u), 4096u);
    EXPECT_EQ(DirectionalShadowProjectSettings::NearestResolutionStep(3072u), 2048u) << "a tie takes the smaller step";
    EXPECT_EQ(DirectionalShadowProjectSettings::NearestResolutionStep(100000u), 8192u);

    const auto read = [](const char* body)
    { return DirectionalShadowProjectSettings::ReadFrom(nlohmann::json::parse(body), {}).Resolution; };
    EXPECT_EQ(read(R"({"directionalShadowResolution": 4096})"), std::optional<uint32_t>(4096u));
    EXPECT_EQ(read(R"({"directionalShadowResolution": 5000})"), std::optional<uint32_t>(4096u));
    EXPECT_EQ(read(R"({"directionalShadowResolution": -1})"), std::optional<uint32_t>(1024u));
    EXPECT_EQ(read(R"({"directionalShadowResolution": 1000000000000})"), std::optional<uint32_t>(8192u));
    EXPECT_EQ(read(R"({"directionalShadowResolution": "8192"})"), std::optional<uint32_t>(8192u));
    EXPECT_EQ(read(R"({"directionalShadowResolution": "large"})"), std::nullopt);
    EXPECT_EQ(read(R"({"directionalShadowResolution": true})"), std::nullopt);
    EXPECT_EQ(read(R"({})"), std::nullopt);
    const nlohmann::json unreadable = nlohmann::json::parse(R"({"directionalShadowResolution": 4096.0})");
    EXPECT_EQ(DirectionalShadowProjectSettings::ReadFrom(unreadable, {}).SizeSource(),
              gr::DirectionalShadowSizeSource::UnreadableValue);
}

TEST(DirectionalShadowProjectSettings, NoKeysReadAsTheDefaultSizeAndTheCloseProjection)
{
    const DirectionalShadowProjectSettings settings =
        DirectionalShadowProjectSettings::ReadFrom(nlohmann::json::object(), {});

    EXPECT_FALSE(settings.Resolution.has_value());
    EXPECT_EQ(settings.SizeSource(), gr::DirectionalShadowSizeSource::Default);
    EXPECT_EQ(settings.EffectiveResolution(), DirectionalShadowProjectSettings::kDefaultResolution);
    EXPECT_FALSE(settings.StableProjection);
}

TEST(DirectionalShadowProjectSettings, WriteToIsReadFromsInverseAndRemovesAnUnchosenSize)
{
    DirectionalShadowProjectSettings written;
    written.Resolution = 8192u;
    written.StableProjection = true;
    nlohmann::json rendering = nlohmann::json::parse(R"({"aaMode": "taa"})");
    written.WriteTo(rendering);

    const DirectionalShadowProjectSettings read = DirectionalShadowProjectSettings::ReadFrom(rendering, {});
    EXPECT_EQ(read.Resolution, written.Resolution);
    EXPECT_TRUE(read.StableProjection);
    EXPECT_EQ(rendering["aaMode"], "taa") << "WriteTo changed a key it does not own";

    DirectionalShadowProjectSettings{}.WriteTo(rendering);
    EXPECT_FALSE(rendering.contains("directionalShadowResolution"));
    EXPECT_EQ(rendering["directionalShadowProjection"], "close");
}

TEST_F(DirectionalShadowProjectSettingsTest, ABuiltGameDrawsTheSunsShadowAtTheProjectsSizeAndProjection)
{
    AuthorProjectSettings(R"({"directionalShadowResolution": 4096, "directionalShadowProjection": "stable"})");
    const GameEngine::GameConfig shipped = GameEngine::LoadGameConfig(Export());

    // RuntimeHost::InitRendering's apply, from the Player's RuntimeHostDesc.
    er::RenderServices rs;
    shipped.directionalShadows.ApplyTo(rs);

    const auto* feature = rs.GetFeature<er::ShadowMapRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_EQ(feature->GetConfig().Resolution, 4096u);
    EXPECT_EQ(feature->GetShadowProjection(), er::ShadowProjection::Stable);
    EXPECT_EQ(feature->GetResolutionSource(), gr::DirectionalShadowSizeSource::ProjectSetting);
}

TEST_F(DirectionalShadowProjectSettingsTest, AProjectWithNoKeysShipsAndDrawsTheDefaults)
{
    AuthorProjectSettings(R"({"aaMode": "taa"})");
    const fs::path configPath = Export();

    EXPECT_FALSE(ShippedRendering(configPath).contains("directionalShadowResolution"))
        << "the export named a size that the project never chose";

    er::RenderServices rs;
    GameEngine::LoadGameConfig(configPath).directionalShadows.ApplyTo(rs);
    const auto* feature = rs.GetFeature<er::ShadowMapRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_EQ(feature->GetConfig().Resolution, DirectionalShadowProjectSettings::kDefaultResolution);
    EXPECT_EQ(feature->GetShadowProjection(), er::ShadowProjection::Close);
    EXPECT_EQ(feature->GetResolutionSource(), gr::DirectionalShadowSizeSource::Default);
}

// A new project has no settings file. Its built game, and a renderer that no project settings reached, draw the
// sun's shadow at 4096.
TEST_F(DirectionalShadowProjectSettingsTest, ANewProjectDrawsTheSunsShadowAt4096)
{
    er::RenderServices rs;
    GameEngine::LoadGameConfig(Export()).directionalShadows.ApplyTo(rs);

    const auto* feature = rs.GetFeature<er::ShadowMapRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_EQ(feature->GetConfig().Resolution, 4096u);
    EXPECT_EQ(feature->GetResolutionSource(), gr::DirectionalShadowSizeSource::Default);
    EXPECT_EQ(er::CascadedShadowConfig{}.Resolution, 4096u)
        << "the renderer's size before any project settings apply is not the project default";
}

TEST(DirectionalShadowProjectSettings, ApplyingAProjectWithNoKeysDropsThePreviousProjectsValues)
{
    er::RenderServices rs;
    DirectionalShadowProjectSettings previous;
    previous.Resolution = 8192u;
    previous.StableProjection = true;
    previous.ApplyTo(rs);

    DirectionalShadowProjectSettings{}.ApplyTo(rs);

    const auto* feature = rs.GetFeature<er::ShadowMapRenderFeature>();
    ASSERT_NE(feature, nullptr);
    EXPECT_EQ(feature->GetConfig().Resolution, DirectionalShadowProjectSettings::kDefaultResolution);
    EXPECT_EQ(feature->GetShadowProjection(), er::ShadowProjection::Close);
    EXPECT_EQ(feature->GetResolutionSource(), gr::DirectionalShadowSizeSource::Default);
}

} // namespace
