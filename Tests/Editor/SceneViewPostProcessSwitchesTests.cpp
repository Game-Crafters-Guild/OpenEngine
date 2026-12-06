// The Scene View toolbar's switches on the view's blended settings. Post processing or Bloom
// off leaves no bloom gate active, the depth veil included; tonemapping off shows no look on
// HDR and the Neutral look on SDR; Fog off turns off only the fogs, local volumes included, and persists.

#include <gtest/gtest.h>

#include "SceneView/SceneViewPostProcessSwitches.h"

#include "Components/Rendering/Look.h"
#include "Editor/Settings/SceneViewSettings.h"
#include "Editor/Settings/SettingsStore.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/VolumetricFogTypes.h"
#include "ScopedEditorUserDataRoot.h"
#include "TestTempDir.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

using GameEngine::Editor::ApplySceneViewPostProcessSwitches;
using GameEngine::Editor::SceneViewPostProcessSwitches;
using GameEngine::Editor::SceneViewSettings;
using GameEngine::Engine::Renderer::PostProcessSettings;
using GameEngine::Engine::Renderer::PostProcessViewOutput;
using GameEngine::Engine::Renderer::VolumetricFogLocalVolume;

namespace
{
// The bloom assertions do not depend on the display.
constexpr bool kSdrOutput = false;

// Applies the switches to a view that has no local fog volume.
void ApplyWithNoLocalFog(const SceneViewPostProcessSwitches& switches, bool hdrOutputActive,
                         PostProcessSettings& settings)
{
    std::vector<VolumetricFogLocalVolume> noLocalFog;
    ApplySceneViewPostProcessSwitches(switches, hdrOutputActive, settings, noLocalFog);
}

PostProcessSettings BloomWithDepthVeilAndLensDirt()
{
    PostProcessSettings settings{};
    settings.BloomIntensity = 0.45f;
    settings.BloomScatteringAmount = 0.3f;
    settings.BloomDepthVeilEnabled = 1;
    settings.BloomDepthVeilIntensity = 1.0f;
    settings.BloomDepthVeilStart = 0.0f;
    settings.BloomDepthVeilEnd = 15.0f;
    settings.BloomLensDirtEnabled = 1;
    settings.BloomLensDirtIntensity = 1.0f;
    return settings;
}

// Height fog and volumetric fog both active, with the other effects of the menu on.
PostProcessSettings FogWithTheOtherEffects()
{
    PostProcessSettings settings = BloomWithDepthVeilAndLensDirt();
    settings.HeightFogIntensity = 1.0f;
    settings.HeightFogDensity = 1.0f;
    settings.HeightFogDistanceFogEnabled = 1;
    settings.HeightFogSmoothLength = 150.0f;
    settings.VolumetricFogIntensity = 1.0f;
    settings.VolumetricFogDensity = 0.02f;
    settings.VolumetricFogTemporalEnabled = 1;
    settings.VolumetricFogTemporalBlend = 0.92f;
    settings.ColorFilterIntensity = 0.5f;
    settings.CasStrength = 0.5f;
    settings.CrtIntensity = 0.5f;
    settings.Look = static_cast<int32_t>(GameEngine::Components::Look::Filmic);
    return settings;
}

// Points the editor preferences at a fresh directory for one test and restores the Fog switch afterward.
class ScopedFogPreference
{
  public:
    ScopedFogPreference()
        : m_Root(GameEngine::TestUtils::MakeUniqueTempDirectory("SceneViewFogSwitch")),
          m_Fog(SceneViewSettings::Get().GetPostFxFogEnabled()),
          m_UserData(m_Root)
    {
    }
    ~ScopedFogPreference()
    {
        SceneViewSettings::Get().SetPostFxFogEnabled(m_Fog);
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

  private:
    std::filesystem::path m_Root;
    bool m_Fog = true;
    ScopedEditorUserDataRoot m_UserData;
};
} // namespace

TEST(SceneViewPostProcessSwitches, PostProcessingOrBloomOffTurnsTheWholeBloomOff)
{
    const PostProcessSettings authored = BloomWithDepthVeilAndLensDirt();
    ASSERT_TRUE(authored.IsBloomHighlightsActive());
    ASSERT_TRUE(authored.IsBloomScatteringActive());
    ASSERT_TRUE(authored.IsBloomLensDirtActive());

    PostProcessSettings allOn = authored;
    ApplyWithNoLocalFog({}, kSdrOutput, allOn);
    EXPECT_TRUE(allOn.IsBloomHighlightsActive()) << "every switch on leaves bloom running";
    EXPECT_TRUE(allOn.IsBloomScatteringActive());

    const struct
    {
        const char* Label;
        SceneViewPostProcessSwitches Switches;
    } cases[] = {
        {"post processing off", {.PostProcessing = false}},
        {"Bloom off", {.Bloom = false}},
    };
    for (const auto& c : cases)
    {
        PostProcessSettings settings = authored;
        ApplyWithNoLocalFog(c.Switches, kSdrOutput, settings);
        EXPECT_FALSE(settings.IsBloomActive()) << c.Label;
        EXPECT_FALSE(settings.IsBloomHighlightsActive()) << c.Label << ": the depth veil keeps highlights on";
        EXPECT_FALSE(settings.IsBloomScatteringActive()) << c.Label;
        EXPECT_FALSE(settings.IsBloomLensDirtActive()) << c.Label;
    }
}

TEST(SceneViewPostProcessSwitches, TonemappingOffShowsNoLookOnHdrAndNeutralOnSdr)
{
    PostProcessSettings authored{};
    authored.Look = static_cast<int32_t>(GameEngine::Components::Look::Filmic);

    PostProcessSettings allOn = authored;
    ApplyWithNoLocalFog({}, /*hdrOutputActive=*/true, allOn);
    EXPECT_EQ(allOn.ViewOutput, PostProcessViewOutput::Look) << "every switch on shows the look";
    EXPECT_EQ(allOn.Look, authored.Look);

    const struct
    {
        const char* Label;
        SceneViewPostProcessSwitches Switches;
    } cases[] = {
        {"post processing off", {.PostProcessing = false}},
        {"tonemapping off", {.Tonemap = false}},
    };
    for (const auto& c : cases)
    {
        PostProcessSettings hdr = authored;
        ApplyWithNoLocalFog(c.Switches, /*hdrOutputActive=*/true, hdr);
        EXPECT_EQ(hdr.ViewOutput, PostProcessViewOutput::NoLook) << c.Label << " on HDR";

        PostProcessSettings sdr = authored;
        ApplyWithNoLocalFog(c.Switches, /*hdrOutputActive=*/false, sdr);
        EXPECT_EQ(sdr.ViewOutput, PostProcessViewOutput::Look) << c.Label << " on SDR";
        EXPECT_EQ(sdr.Look, static_cast<int32_t>(GameEngine::Components::Look::Neutral)) << c.Label << " on SDR";
    }
}

TEST(SceneViewPostProcessSwitches, FogIsOnByDefaultAndChangesNothing)
{
    EXPECT_TRUE(SceneViewPostProcessSwitches{}.Fog);

    const PostProcessSettings authored = FogWithTheOtherEffects();
    ASSERT_TRUE(authored.IsHeightFogActive());
    ASSERT_TRUE(authored.IsVolumetricFogActive());

    PostProcessSettings allOn = authored;
    ApplyWithNoLocalFog({}, kSdrOutput, allOn);
    EXPECT_TRUE(allOn.IsHeightFogActive());
    EXPECT_TRUE(allOn.IsVolumetricFogActive());
    EXPECT_EQ(allOn.VolumetricFogTemporalEnabled, authored.VolumetricFogTemporalEnabled);
    EXPECT_FLOAT_EQ(allOn.VolumetricFogTemporalBlend, authored.VolumetricFogTemporalBlend);
}

TEST(SceneViewPostProcessSwitches, FogOffTurnsBothFogsOffAndLeavesTheOtherEffects)
{
    const PostProcessSettings authored = FogWithTheOtherEffects();
    PostProcessSettings settings = authored;
    ApplyWithNoLocalFog({.Fog = false}, kSdrOutput, settings);

    EXPECT_FALSE(settings.IsHeightFogActive());
    EXPECT_FALSE(settings.IsVolumetricFogActive());
    EXPECT_EQ(settings.VolumetricFogTemporalEnabled, 0) << "no fog history is blended in";

    EXPECT_TRUE(settings.IsBloomHighlightsActive());
    EXPECT_TRUE(settings.IsBloomLensDirtActive());
    EXPECT_FLOAT_EQ(settings.ColorFilterIntensity, authored.ColorFilterIntensity);
    EXPECT_FLOAT_EQ(settings.CasStrength, authored.CasStrength);
    EXPECT_FLOAT_EQ(settings.CrtIntensity, authored.CrtIntensity);
    EXPECT_EQ(settings.Look, authored.Look);
    EXPECT_EQ(settings.ViewOutput, authored.ViewOutput);
}

TEST(SceneViewPostProcessSwitches, PostProcessingOffTurnsFogOffWithFogOn)
{
    PostProcessSettings settings = FogWithTheOtherEffects();
    ApplyWithNoLocalFog({.PostProcessing = false, .Fog = true}, kSdrOutput, settings);
    EXPECT_FALSE(settings.IsHeightFogActive());
    EXPECT_FALSE(settings.IsVolumetricFogActive());
    EXPECT_FALSE(settings.IsBloomActive());
}

// A local volume turns the volumetric fog pass on by itself, so Fog off or post processing off
// leaves the view no local fog volume; every switch on keeps them.
TEST(SceneViewPostProcessSwitches, FogOffOrPostProcessingOffEmptiesTheLocalFogVolumes)
{
    const std::vector<VolumetricFogLocalVolume> authored(2);

    PostProcessSettings allOnSettings = FogWithTheOtherEffects();
    std::vector<VolumetricFogLocalVolume> allOn = authored;
    ApplySceneViewPostProcessSwitches({}, kSdrOutput, allOnSettings, allOn);
    EXPECT_EQ(allOn.size(), authored.size()) << "every switch on keeps the local volumes";

    const struct
    {
        const char* Label;
        SceneViewPostProcessSwitches Switches;
    } cases[] = {
        {"Fog off", {.Fog = false}},
        {"post processing off", {.PostProcessing = false}},
    };
    for (const auto& c : cases)
    {
        PostProcessSettings settings = FogWithTheOtherEffects();
        std::vector<VolumetricFogLocalVolume> localFogVolumes = authored;
        ApplySceneViewPostProcessSwitches(c.Switches, kSdrOutput, settings, localFogVolumes);
        EXPECT_TRUE(localFogVolumes.empty()) << c.Label;
    }
}

// The menu shows the Fog row for a scene that has either fog effect, and for no other effect.
TEST(SceneViewPostProcessSwitches, TheFogRowCoversHeightFogAndVolumetricFogOnly)
{
    EXPECT_TRUE(GameEngine::Editor::IsSceneViewFogEffect("Height Fog"));
    EXPECT_TRUE(GameEngine::Editor::IsSceneViewFogEffect("Volumetric Fog"));
    EXPECT_FALSE(GameEngine::Editor::IsSceneViewFogEffect("Atmospheric Cloud Layer"));
    EXPECT_FALSE(GameEngine::Editor::IsSceneViewFogEffect("Bloom Effect"));
}

TEST(SceneViewPostProcessSwitches, TheFogSwitchPersists)
{
    ScopedFogPreference scope;
    SceneViewSettings& settings = SceneViewSettings::Get();

    settings.SetPostFxFogEnabled(false);
    {
        auto prefs = GameEngine::Editor::OpenEditorPreferences();
        std::string err;
        ASSERT_TRUE(prefs.Load(&err)) << err;
        bool stored = true;
        ASSERT_TRUE(prefs.TryGetBool("sceneView.postFxFogEnabled", stored));
        EXPECT_FALSE(stored);
    }

    settings.SetPostFxFogEnabled(true);
    {
        auto prefs = GameEngine::Editor::OpenEditorPreferences();
        std::string err;
        ASSERT_TRUE(prefs.Load(&err)) << err;
        prefs.SetBool("sceneView.postFxFogEnabled", false);
        ASSERT_TRUE(prefs.Save(&err)) << err;
    }
    settings.Load();
    EXPECT_FALSE(settings.GetPostFxFogEnabled()) << "the saved choice is read back";
}
