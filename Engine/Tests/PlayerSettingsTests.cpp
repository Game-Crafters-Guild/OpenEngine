// PlayerSettings: the player's quality and display values, their rows, the engine presets and the
// apply to a renderer and a window. A device-less RenderServices stands in for the renderer: its
// setters store the values without a device, so each test reads back what Apply set.

#include "Engine/Rendering/AntiAliasingProjectSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Settings/PlayerSettings.h"
#include "Engine/Settings/PlayerSettingsHost.h"
#include "EngineLogCapture.h"

#include "../Modules/Rendering/Tests/ScopedEnvVar.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <type_traits>
#include <vector>

namespace
{

namespace er = GameEngine::Engine::Renderer;
using GameEngine::Rendering::Tests::ScopedEnvVar;
using GameEngine::Settings::PlayerDisplaySettings;
using GameEngine::Settings::PlayerQualitySettings;
using GameEngine::Settings::PlayerSettingRecord;
using GameEngine::Settings::PlayerSettingRow;
using GameEngine::Settings::PlayerSettings;
using GameEngine::Settings::PlayerSettingsHost;
using GameEngine::Settings::PlayerSettingsPreset;
using GameEngine::Settings::PlayerSettingsTargets;
using GameEngine::Settings::PlayerSettingUnit;
using er::AmbientOcclusionLimit;
using er::AntiAliasingMode;
using er::DynamicResolutionMode;
using er::FxaaQuality;
using er::ScreenSpaceReflectionsLimit;

// A copy would drive the same renderers from a record the engine's object does not hold.
static_assert(!std::is_copy_constructible_v<PlayerSettings> && !std::is_copy_assignable_v<PlayerSettings>);

// The keys of the rows that differ from the chosen preset, in row order.
std::vector<std::string> OverriddenKeys(const PlayerSettings& settings)
{
    std::vector<std::string> keys;
    for (const PlayerSettingRow& row : PlayerSettings::GetRows())
    {
        if (settings.IsOverridden(row))
            keys.emplace_back(row.Key);
    }
    return keys;
}

// A row's value and unit for a test.
struct RowCase
{
    std::string Key;
    double Value = 0.0;
    PlayerSettingUnit Unit = PlayerSettingUnit::None;
};

std::vector<RowCase>::const_iterator FindCase(const std::vector<RowCase>& cases, const PlayerSettingRow& row)
{
    return std::find_if(cases.begin(), cases.end(), [&row](const RowCase& rowCase) { return rowCase.Key == row.Key; });
}

struct FakeWindow
{
    int Width = 0;
    int Height = 0;
    int ResizeCount = 0;
    std::vector<bool> VerticalSyncCalls;
    std::vector<GameEngine::uint32> FrameRateLimitCalls;
};

class PlayerSettingsTest : public ::testing::Test
{
  protected:
    // A game that ships native resolution, TAA, the engine LOD budget and a 1280x720 window, on a
    // device whose MSAA stops at 4x.
    void SetUp() override
    {
        m_Shipped.AntiAliasing = AntiAliasingMode::TAA;
        m_Shipped.MsaaSamples = 4u;
        m_ShippedDisplay.WindowWidth = 1280u;
        m_ShippedDisplay.WindowHeight = 720u;
        m_Window.Width = 1280;
        m_Window.Height = 720;
        PlayerSettingsHost::SetShippedValues(m_Settings, m_Shipped, m_ShippedDisplay, {4u, false});
        PlayerSettingsHost::SetTargets(m_Settings, [this] { return Targets(); });
    }

    PlayerSettingsTargets Targets()
    {
        PlayerSettingsTargets targets;
        targets.Renderers.push_back(&m_Renderer);
        targets.GetWindowSize = [this](int& width, int& height)
        {
            width = m_Window.Width;
            height = m_Window.Height;
        };
        targets.SetWindowSize = [this](int width, int height)
        {
            m_Window.Width = width;
            m_Window.Height = height;
            ++m_Window.ResizeCount;
        };
        targets.SetVerticalSync = [this](bool enabled) { m_Window.VerticalSyncCalls.push_back(enabled); };
        targets.SetFrameRateLimit = [this](GameEngine::uint32 framesPerSecond)
        { m_Window.FrameRateLimitCalls.push_back(framesPerSecond); };
        return targets;
    }

    // The appliers skip a step that an environment override holds.
    ScopedEnvVar m_NoAAModeOverride{"GE_AA_MODE", nullptr};
    ScopedEnvVar m_NoRenderScaleOverride{"GE_TAA_RENDER_SCALE", nullptr};
    PlayerQualitySettings m_Shipped;
    PlayerDisplaySettings m_ShippedDisplay;
    er::RenderServices m_Renderer;
    FakeWindow m_Window;
    PlayerSettings m_Settings;
};

// Every row reads and writes its own field in its unit, is stored by Set, and reaches the setter it
// names. The render scale row is in percent.
TEST_F(PlayerSettingsTest, EveryRowSetsAndAppliesToItsEngineSetter)
{
    const std::vector<RowCase> wanted = {
        {"antiAliasing", static_cast<double>(AntiAliasingMode::FXAA)},
        {"msaaSamples", 2.0},
        {"fxaaQuality", static_cast<double>(FxaaQuality::Fast)},
        {"renderScaleMode", static_cast<double>(DynamicResolutionMode::Fixed)},
        {"renderScale", 50.0, PlayerSettingUnit::Percent},
        {"dynamicResolutionTargetFps", 30.0, PlayerSettingUnit::FramesPerSecond},
        {"drawWorldAtFullDensity", 1.0},
        {"lodErrorBudgetPx", 25.0, PlayerSettingUnit::Pixels},
        {"reflectionsLimit", static_cast<double>(ScreenSpaceReflectionsLimit::Low)},
        {"ambientOcclusionLimit", static_cast<double>(AmbientOcclusionLimit::Medium)},
        {"windowWidth", 1600.0, PlayerSettingUnit::ScreenCoordinates},
        {"windowHeight", 900.0, PlayerSettingUnit::ScreenCoordinates},
        {"verticalSync", 0.0},
        {"frameRateLimit", 60.0, PlayerSettingUnit::FramesPerSecond},
    };
    ASSERT_EQ(PlayerSettings::GetRows().size(), wanted.size()) << "a row has no case here";

    PlayerQualitySettings quality = m_Settings.GetQuality();
    PlayerDisplaySettings display = m_Settings.GetDisplay();
    for (const auto& row : PlayerSettings::GetRows())
    {
        const auto it = FindCase(wanted, row);
        ASSERT_NE(it, wanted.end()) << row.Key;
        EXPECT_EQ(row.Unit, it->Unit) << row.Key;
        ASSERT_NE(row.Read(quality, display), it->Value) << row.Key << " already has the value";
        row.Write(quality, display, it->Value);
        EXPECT_EQ(row.Read(quality, display), it->Value) << row.Key;
    }
    m_Settings.SetQuality(quality);
    m_Settings.SetDisplay(display);
    for (const auto& row : PlayerSettings::GetRows())
        EXPECT_EQ(row.Read(m_Settings.GetQuality(), m_Settings.GetDisplay()), FindCase(wanted, row)->Value)
            << row.Key;

    m_Settings.Apply();
    EXPECT_EQ(m_Renderer.GetDefaultAntiAliasingMode(), AntiAliasingMode::FXAA);
    EXPECT_EQ(m_Renderer.GetDefaultMSAASampleCount(), 2u);
    EXPECT_EQ(m_Renderer.GetFxaaQuality(), FxaaQuality::Fast);
    EXPECT_EQ(m_Renderer.GetDynamicResolutionMode(), DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(m_Renderer.GetDefaultRenderScale(), 0.5f);
    EXPECT_FLOAT_EQ(m_Renderer.GetDynamicResolutionConfig().TargetGpuMs, 1000.0f / 30.0f);
    m_Renderer.SetPixelDensity(2.0f);
    EXPECT_FLOAT_EQ(m_Renderer.ResolveViewRenderScale(GameEngine::Rendering::ViewId{1u}), 0.5f)
        << "full density is on, so the density does not lower the scale";
    EXPECT_FLOAT_EQ(m_Renderer.GetLODErrorBudgetPx(), 25.0f);
    EXPECT_EQ(m_Renderer.GetReflectionsLimit(), ScreenSpaceReflectionsLimit::Low);
    EXPECT_EQ(m_Renderer.GetAmbientOcclusionLimit(), AmbientOcclusionLimit::Medium);
    EXPECT_EQ(m_Window.Width, 1600);
    EXPECT_EQ(m_Window.Height, 900);
    EXPECT_EQ(m_Window.VerticalSyncCalls, std::vector<bool>{false});
    EXPECT_EQ(m_Window.FrameRateLimitCalls, std::vector<GameEngine::uint32>{60u});

    // Every render scale on the row's step reads back exactly, so a screen shows the stored percent.
    for (const auto& row : PlayerSettings::GetRows())
        for (double percent = row.Min; row.Unit == PlayerSettingUnit::Percent && percent <= row.Max; percent += row.Step)
        {
            row.Write(quality, display, percent);
            EXPECT_EQ(row.Read(quality, display), percent) << row.Key;
        }
}

// A view with 2 or more samples has no screen-space reflections, so their row is out of effect there and no
// override of the preset. MSAA at one sample draws them.
TEST_F(PlayerSettingsTest, TheReflectionsRowIsOutOfEffectWithMoreThanOneSample)
{
    const auto rows = PlayerSettings::GetRows();
    const auto row = std::find_if(rows.begin(), rows.end(),
                                  [](const PlayerSettingRow& r) { return std::string_view(r.Key) == "reflectionsLimit"; });
    ASSERT_NE(row, rows.end());
    ASSERT_NE(row->InEffect, nullptr);
    PlayerQualitySettings quality = m_Settings.GetQuality();
    quality.ReflectionsLimit = ScreenSpaceReflectionsLimit::Off;
    for (const AntiAliasingMode mode : {AntiAliasingMode::Off, AntiAliasingMode::MSAA, AntiAliasingMode::TAA,
                                        AntiAliasingMode::FXAA, AntiAliasingMode::SMAA, AntiAliasingMode::TemporalFXAA})
        for (const GameEngine::uint32 samples : {1u, 2u, 4u})
        {
            SCOPED_TRACE(::testing::Message() << "mode " << static_cast<int>(mode) << ", " << samples << " samples");
            quality.AntiAliasing = mode;
            quality.MsaaSamples = samples;
            const bool drawn = mode != AntiAliasingMode::MSAA || samples == 1u;
            EXPECT_EQ(row->InEffect(quality), drawn);
            m_Settings.SetQuality(quality);
            EXPECT_EQ(m_Settings.IsOverridden(*row), drawn);
        }
}

// Apply runs only the steps whose values changed: a new anti-aliasing mode does not restart
// dynamic resolution, and an unchanged window is not resized.
TEST_F(PlayerSettingsTest, ApplyRunsOnlyTheStepsThatChanged)
{
    PlayerQualitySettings quality = m_Settings.GetQuality();
    quality.RenderScaleMode = DynamicResolutionMode::Dynamic;
    m_Settings.SetQuality(quality);
    m_Settings.Apply();
    ASSERT_EQ(m_Renderer.GetDynamicResolutionMode(), DynamicResolutionMode::Dynamic);
    // The controller moved the scale; a render-scale apply would reset it to 1.0.
    m_Renderer.SetDefaultRenderScale(0.6f);

    quality.AntiAliasing = AntiAliasingMode::SMAA;
    m_Settings.SetQuality(quality);
    m_Settings.Apply();
    EXPECT_EQ(m_Renderer.GetDefaultAntiAliasingMode(), AntiAliasingMode::SMAA);
    EXPECT_FLOAT_EQ(m_Renderer.GetDefaultRenderScale(), 0.6f);
    EXPECT_EQ(m_Window.ResizeCount, 0);

    // A window that already has the new size is not resized again.
    PlayerDisplaySettings display = m_Settings.GetDisplay();
    display.WindowWidth = 1600u;
    display.WindowHeight = 900u;
    m_Settings.SetDisplay(display);
    m_Settings.Apply();
    ASSERT_EQ(m_Window.ResizeCount, 1);
    m_Window.Width = 1280;
    m_Window.Height = 720;
    m_Settings.SetDisplay(m_ShippedDisplay);
    m_Settings.Apply();
    EXPECT_EQ(m_Window.ResizeCount, 1);
}

// Set clamps a range value into its range and onto its step, and keeps the current value for a
// choice that does not exist or a value that is not a number, with a warning that names the key.
// MSAA goes down to the device's cap.
TEST_F(PlayerSettingsTest, SetClampsRangesAndRefusesUnknownChoices)
{
    PlayerQualitySettings quality = m_Settings.GetQuality();
    quality.RenderScale = 5.0f;
    quality.DynamicResolutionTargetFps = 1000.0f;
    quality.LodErrorBudgetPx = -5.0f;
    quality.AntiAliasing = static_cast<AntiAliasingMode>(42);
    quality.MsaaSamples = 3u;
    std::vector<std::string> warnings;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        m_Settings.SetQuality(quality);
        Logger::Log::Flush();
    }
    ASSERT_EQ(warnings.size(), 2u) << "one warning for the mode and one for the sample count";
    EXPECT_NE(warnings[0].find("SetQuality: 'antiAliasing' is set to 42"), std::string::npos)
        << warnings[0];
    EXPECT_FLOAT_EQ(m_Settings.GetQuality().RenderScale, er::kMaxRenderScale);
    EXPECT_FLOAT_EQ(m_Settings.GetQuality().DynamicResolutionTargetFps, 240.0f);
    EXPECT_FLOAT_EQ(m_Settings.GetQuality().LodErrorBudgetPx, 0.0f);
    EXPECT_EQ(m_Settings.GetQuality().AntiAliasing, m_Shipped.AntiAliasing);
    EXPECT_EQ(m_Settings.GetQuality().MsaaSamples, m_Shipped.MsaaSamples);

    quality = m_Settings.GetQuality();
    quality.RenderScale = 0.333f;
    quality.LodErrorBudgetPx = std::numeric_limits<float>::quiet_NaN();
    quality.MsaaSamples = 8u;
    m_Settings.SetQuality(quality);
    EXPECT_FLOAT_EQ(m_Settings.GetQuality().RenderScale, 0.33f);
    EXPECT_FLOAT_EQ(m_Settings.GetQuality().LodErrorBudgetPx, 0.0f);
    EXPECT_EQ(m_Settings.GetQuality().MsaaSamples, 4u);

    PlayerDisplaySettings display;
    display.WindowWidth = 100u;
    display.WindowHeight = 100000u;
    m_Settings.SetDisplay(display);
    EXPECT_EQ(m_Settings.GetDisplay().WindowWidth, 640u);
    EXPECT_EQ(m_Settings.GetDisplay().WindowHeight, 16384u);
}

// A player can drag the window to a size that the rows do not give. A change of another display setting
// leaves it alone, and a size the game asks for is still clamped.
TEST_F(PlayerSettingsTest, AnotherDisplaySettingDoesNotResizeAWindowOutsideTheRange)
{
    m_Window.Width = 500;
    m_Window.Height = 400;
    PlayerDisplaySettings display = m_Settings.GetDisplay();
    display.VerticalSync = false;
    display.FrameRateLimit = 60u;
    m_Settings.SetDisplay(display);
    m_Settings.Apply();
    EXPECT_EQ(m_Window.ResizeCount, 0);
    EXPECT_EQ(m_Window.Width, 500);
    EXPECT_EQ(m_Window.Height, 400);
    EXPECT_EQ(m_Settings.GetDisplay(), display);
    EXPECT_EQ(m_Window.VerticalSyncCalls, std::vector<bool>{false});

    display.WindowWidth = 501u;
    m_Settings.SetDisplay(display);
    m_Settings.Apply();
    EXPECT_EQ(m_Window.Width, 640);
    EXPECT_EQ(m_Window.Height, 400);
}

// High is the shipped table. Medium and Low take the tier design's values: TAA in place of MSAA,
// a fixed scale of at most 0.85 and 0.67, and the LOD budget times 1.4 and 2.0. They never raise a
// cost: another shipped mode stays, dynamic resolution stays, and the scale and budget only fall.
TEST_F(PlayerSettingsTest, EnginePresetsTakeTheTierValuesAndNeverRaiseAShippedCost)
{
    const auto effectiveScale = [](const PlayerQualitySettings& quality)
    {
        return quality.RenderScaleMode == DynamicResolutionMode::Off ? 1.0f : quality.RenderScale;
    };
    std::vector<PlayerQualitySettings> shippedTables;
    for (const AntiAliasingMode mode : {AntiAliasingMode::Off, AntiAliasingMode::MSAA, AntiAliasingMode::TAA,
                                        AntiAliasingMode::FXAA, AntiAliasingMode::SMAA, AntiAliasingMode::TemporalFXAA})
    {
        PlayerQualitySettings native;
        native.AntiAliasing = mode;
        PlayerQualitySettings low = native;
        low.RenderScaleMode = DynamicResolutionMode::Fixed;
        low.RenderScale = 0.5f;
        low.LodErrorBudgetPx = 60.0f;
        PlayerQualitySettings supersampled = native;
        supersampled.RenderScaleMode = DynamicResolutionMode::Fixed;
        supersampled.RenderScale = 1.5f;
        PlayerQualitySettings dynamic = native;
        dynamic.RenderScaleMode = DynamicResolutionMode::Dynamic;
        dynamic.RenderScale = 0.9f;
        dynamic.LodErrorBudgetPx = 2.0f;
        // A shipped budget above the row's maximum: the presets keep it.
        PlayerQualitySettings coarse = native;
        coarse.LodErrorBudgetPx = 150.0f;
        // MSAA at one sample draws no anti-aliasing, so the presets keep it.
        PlayerQualitySettings singleSample = native;
        singleSample.MsaaSamples = 1u;
        PlayerQualitySettings fullDensity = native;
        fullDensity.DrawWorldAtFullDensity = true;
        PlayerQualitySettings fewReflections = native;
        fewReflections.ReflectionsLimit = ScreenSpaceReflectionsLimit::Low;
        PlayerQualitySettings coarseOcclusion = native;
        coarseOcclusion.AmbientOcclusionLimit = AmbientOcclusionLimit::Low;
        shippedTables.insert(shippedTables.end(), {native, low, supersampled, dynamic, coarse, singleSample,
                                                   fullDensity, fewReflections, coarseOcclusion});
    }

    for (const PlayerQualitySettings& shipped : shippedTables)
    {
        PlayerSettingsHost::SetShippedValues(m_Settings, shipped, m_ShippedDisplay, {8u, false});
        const auto& presets = m_Settings.GetPresets();
        ASSERT_EQ(presets.size(), 3u);
        EXPECT_EQ(presets[0].Name, "Low");
        EXPECT_EQ(presets[1].Name, "Medium");
        EXPECT_EQ(presets[2].Name, "High");
        EXPECT_EQ(presets[2].Quality, shipped);
        EXPECT_EQ(m_Settings.GetDefaultPresetIndex(), 2u);
        const AntiAliasingMode lowerMode = shipped.AntiAliasing == AntiAliasingMode::MSAA && shipped.MsaaSamples > 1u
                                               ? AntiAliasingMode::TAA
                                               : shipped.AntiAliasing;
        for (std::size_t index = 0; index < 2; ++index)
        {
            const PlayerQualitySettings& quality = presets[index].Quality;
            const float budgetScale = index == 0 ? 2.0f : 1.4f;
            EXPECT_EQ(quality.AntiAliasing, lowerMode) << presets[index].Name;
            EXPECT_LE(effectiveScale(quality), effectiveScale(shipped)) << presets[index].Name;
            EXPECT_FLOAT_EQ(quality.LodErrorBudgetPx,
                            std::max(shipped.LodErrorBudgetPx, std::min(shipped.LodErrorBudgetPx * budgetScale, 100.0f)))
                << presets[index].Name << " (the row's maximum is 100 px)";
            EXPECT_EQ(quality.MsaaSamples, shipped.MsaaSamples) << presets[index].Name;
            EXPECT_EQ(quality.FxaaQuality, shipped.FxaaQuality) << presets[index].Name;
            // MSAA draws without reflections, so TAA in its place must not turn them on.
            EXPECT_EQ(quality.ReflectionsLimit, lowerMode == shipped.AntiAliasing ? shipped.ReflectionsLimit
                                                                                  : ScreenSpaceReflectionsLimit::Off)
                << presets[index].Name << " of a game that ships mode " << static_cast<int>(shipped.AntiAliasing);
            EXPECT_EQ(quality.AmbientOcclusionLimit, shipped.AmbientOcclusionLimit) << presets[index].Name;
            EXPECT_EQ(quality.DynamicResolutionTargetFps, shipped.DynamicResolutionTargetFps);
            EXPECT_FALSE(quality.DrawWorldAtFullDensity) << presets[index].Name << " draws at one pixel per point";
            if (shipped.RenderScaleMode == DynamicResolutionMode::Dynamic)
            {
                EXPECT_EQ(quality.RenderScaleMode, DynamicResolutionMode::Dynamic) << presets[index].Name;
            }
        }
    }

    // The engine default (4x MSAA, native, 10 px): Low and Medium draw with TAA at a fixed scale.
    PlayerQualitySettings engineDefault;
    engineDefault.AntiAliasing = AntiAliasingMode::MSAA;
    PlayerSettingsHost::SetShippedValues(m_Settings, engineDefault, m_ShippedDisplay, {8u, false});
    const PlayerQualitySettings& low = m_Settings.GetPresets()[0].Quality;
    const PlayerQualitySettings& medium = m_Settings.GetPresets()[1].Quality;
    EXPECT_EQ(low.AntiAliasing, AntiAliasingMode::TAA);
    EXPECT_EQ(low.RenderScaleMode, DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(low.RenderScale, 0.67f);
    EXPECT_FLOAT_EQ(low.LodErrorBudgetPx, 20.0f);
    EXPECT_EQ(medium.AntiAliasing, AntiAliasingMode::TAA);
    EXPECT_FLOAT_EQ(medium.RenderScale, 0.85f);
    EXPECT_FLOAT_EQ(medium.LodErrorBudgetPx, 14.0f);
}

// ChoosePreset gives exactly the preset's table and makes it the chosen preset. A row that differs
// from the chosen table and is in effect is an override, also when the values equal another preset.
TEST_F(PlayerSettingsTest, ChoosePresetSetsTheChosenPresetAndAChangedRowIsAnOverride)
{
    EXPECT_EQ(m_Settings.GetChosenPresetIndex(), 2u);
    EXPECT_TRUE(OverriddenKeys(m_Settings).empty());

    PlayerDisplaySettings display = m_Settings.GetDisplay();
    display.WindowWidth = 1600u;
    m_Settings.SetDisplay(display);
    ASSERT_TRUE(m_Settings.ChoosePreset(1));
    EXPECT_EQ(m_Settings.GetChosenPresetIndex(), 1u);
    EXPECT_EQ(m_Settings.GetQuality(), m_Settings.GetPresets()[1].Quality);
    EXPECT_EQ(m_Settings.GetDisplay().WindowWidth, 1600u) << "a preset changed a display value";
    EXPECT_TRUE(OverriddenKeys(m_Settings).empty());
    EXPECT_FALSE(m_Settings.ChoosePreset(3));
    EXPECT_EQ(m_Settings.GetChosenPresetIndex(), 1u);

    // MSAA samples do nothing under TAA, so they are no override.
    PlayerQualitySettings quality = m_Settings.GetQuality();
    quality.MsaaSamples = 1u;
    m_Settings.SetQuality(quality);
    EXPECT_TRUE(OverriddenKeys(m_Settings).empty());

    // "Medium, 2 overrides".
    quality.LodErrorBudgetPx = 40.0f;
    quality.AntiAliasing = AntiAliasingMode::FXAA;
    m_Settings.SetQuality(quality);
    EXPECT_EQ(OverriddenKeys(m_Settings), (std::vector<std::string>{"antiAliasing", "lodErrorBudgetPx"}));

    // Values equal to the Low table by hand stay overrides of the chosen Medium.
    m_Settings.SetQuality(m_Settings.GetPresets()[0].Quality);
    EXPECT_EQ(m_Settings.GetChosenPresetIndex(), 1u);
    EXPECT_EQ(OverriddenKeys(m_Settings), (std::vector<std::string>{"renderScale", "lodErrorBudgetPx"}));

    // New presets: the default preset is the chosen one, and the values do not change.
    const PlayerQualitySettings before = m_Settings.GetQuality();
    ASSERT_TRUE(m_Settings.SetPresets({{"A", m_Shipped}, {"B", m_Shipped}}, 0u));
    EXPECT_EQ(m_Settings.GetChosenPresetIndex(), 0u);
    EXPECT_EQ(m_Settings.GetQuality(), before);
    m_Settings.ResetToDefaults();
    EXPECT_TRUE(OverriddenKeys(m_Settings).empty());
}

// A project may ship a LOD budget of 0 px, the lowest value its settings store. The row keeps it,
// so a screen that sets the values it read shows the shipped preset with no override.
TEST_F(PlayerSettingsTest, AShippedZeroPixelLodBudgetIsNoOverride)
{
    PlayerQualitySettings shipped = m_Shipped;
    shipped.LodErrorBudgetPx = 0.0f;
    PlayerSettingsHost::SetShippedValues(m_Settings, shipped, m_ShippedDisplay, {4u, false});

    m_Settings.SetQuality(m_Settings.GetQuality());
    EXPECT_FLOAT_EQ(m_Settings.GetQuality().LodErrorBudgetPx, 0.0f);
    EXPECT_EQ(m_Settings.GetChosenPresetIndex(), 2u);
    EXPECT_TRUE(OverriddenKeys(m_Settings).empty());
}

// ResetToDefaults gives the default preset's table and the shipped display values, and makes the
// default preset the chosen one; a game that replaces the presets starts the player on its own default table.
TEST_F(PlayerSettingsTest, ResetToDefaultsUsesTheDefaultPresetAndShippedDisplay)
{
    ASSERT_TRUE(m_Settings.ChoosePreset(0));
    PlayerQualitySettings quality = m_Settings.GetQuality();
    quality.AntiAliasing = AntiAliasingMode::Off;
    m_Settings.SetQuality(quality);
    PlayerDisplaySettings display = m_Settings.GetDisplay();
    display.WindowWidth = 1920u;
    m_Settings.SetDisplay(display);

    m_Settings.ResetToDefaults();
    EXPECT_EQ(m_Settings.GetQuality(), m_Shipped);
    EXPECT_EQ(m_Settings.GetDisplay(), m_ShippedDisplay);
    EXPECT_EQ(m_Settings.GetChosenPresetIndex(), 2u);

    PlayerQualitySettings deck = m_Shipped;
    deck.LodErrorBudgetPx = 30.0f;
    ASSERT_TRUE(m_Settings.SetPresets({{"Deck", deck}, {"High", m_Shipped}}, 0u));
    m_Settings.ResetToDefaults();
    EXPECT_EQ(m_Settings.GetQuality(), deck);
    EXPECT_EQ(m_Settings.GetChosenPresetIndex(), 0u);
}

// SetPresets clamps each table by the rows and the device's MSAA cap. It refuses an empty list, a
// default outside it and a table with a value that names no choice: it returns false, keeps the
// presets, and a warning names the preset, the key and the value.
TEST_F(PlayerSettingsTest, SetPresetsClampsTablesAndRefusesAnUnknownChoice)
{
    EXPECT_FALSE(m_Settings.SetPresets({}, 0u));
    EXPECT_FALSE(m_Settings.SetPresets({{"Deck", m_Shipped}}, 1u));
    EXPECT_EQ(m_Settings.GetPresets().size(), 3u);

    PlayerQualitySettings offRange = m_Shipped;
    offRange.RenderScale = 0.333f;
    offRange.MsaaSamples = 8u;
    ASSERT_TRUE(m_Settings.SetPresets({{"Off range", offRange}}, 0u));
    EXPECT_FLOAT_EQ(m_Settings.GetPresets()[0].Quality.RenderScale, 0.33f);
    EXPECT_EQ(m_Settings.GetPresets()[0].Quality.MsaaSamples, 4u);

    PlayerQualitySettings unknown = m_Shipped;
    unknown.AntiAliasing = static_cast<AntiAliasingMode>(42);
    std::vector<std::string> warnings;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        EXPECT_FALSE(m_Settings.SetPresets({{"High", m_Shipped}, {"Broken", unknown}}, 0u));
        Logger::Log::Flush();
    }
    ASSERT_EQ(m_Settings.GetPresets().size(), 1u);
    EXPECT_EQ(m_Settings.GetPresets()[0].Name, "Off range");
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("preset 'Broken' sets 'antiAliasing' to 42"), std::string::npos)
        << warnings[0];
}

// The display values read the window: after the player drags it, GetDisplay gives its size, an
// Apply with no display change keeps it, and ResetToDefaults then Apply gives the shipped size.
TEST_F(PlayerSettingsTest, ADraggedWindowShowsItsSizeAndResetGivesTheShippedSize)
{
    m_Window.Width = 1000;
    m_Window.Height = 700;
    EXPECT_EQ(m_Settings.GetDisplay().WindowWidth, 1000u);
    EXPECT_EQ(m_Settings.GetDisplay().WindowHeight, 700u);

    PlayerQualitySettings quality = m_Settings.GetQuality();
    quality.AntiAliasing = AntiAliasingMode::FXAA;
    m_Settings.SetQuality(quality);
    m_Settings.Apply();
    EXPECT_EQ(m_Window.ResizeCount, 0) << "an Apply with no display change resized the window";

    m_Settings.ResetToDefaults();
    EXPECT_EQ(m_Settings.GetDisplay(), m_ShippedDisplay);
    m_Settings.Apply();
    EXPECT_EQ(m_Window.Width, 1280);
    EXPECT_EQ(m_Window.Height, 720);
}

// A size set after a drag is a request, also when it is the size the window had before the drag:
// Apply gives it to the window. A set size that the window has already is not a resize.
TEST_F(PlayerSettingsTest, SetDisplayAfterADragGivesTheWindowTheSetSize)
{
    const PlayerDisplaySettings beforeDrag = m_Settings.GetDisplay();
    m_Window.Width = 1000;
    m_Window.Height = 700;
    m_Settings.SetDisplay(beforeDrag);
    m_Settings.Apply();
    EXPECT_EQ(m_Window.Width, 1280);
    EXPECT_EQ(m_Window.Height, 720);
    EXPECT_EQ(m_Window.ResizeCount, 1);

    m_Window.Width = 1000;
    m_Window.Height = 700;
    m_Settings.SetDisplay(m_Settings.GetDisplay());
    m_Settings.Apply();
    EXPECT_EQ(m_Window.ResizeCount, 1) << "a set size equal to the window's size resized it";
}

// Each frame pacing value reaches the host once when it changes. An Apply with the same value does not
// repeat the call, for a backend can recreate the swapchain on it. GetDisplay keeps the values beside
// the size it reads from the window, a frame rate that is no choice is refused, and
// ResetToDefaults gives the shipped values back.
TEST_F(PlayerSettingsTest, FramePacingReachesTheHostOnceForEachChange)
{
    PlayerDisplaySettings display = m_Settings.GetDisplay();
    EXPECT_TRUE(display.VerticalSync);
    EXPECT_EQ(display.FrameRateLimit, 0u);
    display.VerticalSync = false;
    m_Settings.SetDisplay(display);
    EXPECT_TRUE(m_Window.VerticalSyncCalls.empty()) << "a set value reached the host before Apply";
    m_Settings.Apply();
    m_Settings.SetDisplay(m_Settings.GetDisplay());
    m_Settings.Apply();
    EXPECT_EQ(m_Window.VerticalSyncCalls, std::vector<bool>{false});
    EXPECT_TRUE(m_Window.FrameRateLimitCalls.empty());
    EXPECT_EQ(m_Window.ResizeCount, 0) << "a VSync change resized the window";

    m_Window.Width = 1000;
    display = m_Settings.GetDisplay();
    EXPECT_EQ(display.WindowWidth, 1000u);
    EXPECT_FALSE(display.VerticalSync) << "the window's size replaced the other display values";

    display.FrameRateLimit = 120u;
    m_Settings.SetDisplay(display);
    display.FrameRateLimit = 61u;
    m_Settings.SetDisplay(display);
    EXPECT_EQ(m_Settings.GetDisplay().FrameRateLimit, 120u) << "61 is no choice of the row";
    m_Settings.Apply();
    EXPECT_EQ(m_Window.FrameRateLimitCalls, std::vector<GameEngine::uint32>{120u});

    m_Settings.ResetToDefaults();
    m_Settings.Apply();
    EXPECT_EQ(m_Window.VerticalSyncCalls, (std::vector<bool>{false, true}));
    EXPECT_EQ(m_Window.FrameRateLimitCalls, (std::vector<GameEngine::uint32>{120u, 0u}));
}

// RestoreShippedValues undoes a game's values and presets, and the next Apply sends the shipped
// values back to the targets.
TEST_F(PlayerSettingsTest, RestoreShippedValuesUndoesAGamesValuesAndPresets)
{
    PlayerQualitySettings deck = m_Shipped;
    deck.LodErrorBudgetPx = 30.0f;
    ASSERT_TRUE(m_Settings.SetPresets({{"Deck", deck}, {"High", m_Shipped}}, 0u));
    m_Settings.ResetToDefaults();
    PlayerDisplaySettings display = m_Settings.GetDisplay();
    display.WindowWidth = 1600u;
    m_Settings.SetDisplay(display);
    m_Settings.Apply();
    ASSERT_FLOAT_EQ(m_Renderer.GetLODErrorBudgetPx(), 30.0f);

    PlayerSettingsHost::RestoreShippedValues(m_Settings);
    EXPECT_EQ(m_Settings.GetQuality(), m_Shipped);
    EXPECT_EQ(m_Settings.GetDisplay(), m_ShippedDisplay);
    ASSERT_EQ(m_Settings.GetPresets().size(), 3u);
    EXPECT_EQ(m_Settings.GetPresets()[0].Name, "Low");
    EXPECT_EQ(m_Settings.GetDefaultPresetIndex(), 2u);
    EXPECT_EQ(m_Settings.GetChosenPresetIndex(), 2u);
    m_Settings.Apply();
    EXPECT_FLOAT_EQ(m_Renderer.GetLODErrorBudgetPx(), m_Shipped.LodErrorBudgetPx);
    EXPECT_EQ(m_Window.Width, 1280);
}

// The shipped values take this device's default mode for an unchosen mode and a sample count the
// device can create, as the project-settings applier does.
TEST(PlayerSettingsHostTest, QualityFromProjectSettingsResolvesTheLadderAndCapsSamples)
{
    GameEngine::Rendering::AntiAliasingProjectSettings unchosen;
    const PlayerQualitySettings onTwoX =
        PlayerSettingsHost::QualityFromProjectSettings(unchosen, 12.0f, {2u, false});
    EXPECT_EQ(onTwoX.AntiAliasing, AntiAliasingMode::MSAA);
    EXPECT_EQ(onTwoX.MsaaSamples, 2u);
    EXPECT_FLOAT_EQ(onTwoX.LodErrorBudgetPx, 12.0f);
    EXPECT_EQ(
        PlayerSettingsHost::QualityFromProjectSettings(unchosen, 10.0f, {4u, true}).AntiAliasing,
        AntiAliasingMode::TAA);

    GameEngine::Rendering::AntiAliasingProjectSettings chosen;
    chosen.ModeChosen = true;
    chosen.AAMode = AntiAliasingMode::MSAA;
    chosen.MsaaSamples = 8u;
    chosen.ScaleMode = DynamicResolutionMode::Fixed;
    chosen.RenderScale = 0.75f;
    chosen.DrawWorldAtFullDensity = true;
    const PlayerQualitySettings onFourX =
        PlayerSettingsHost::QualityFromProjectSettings(chosen, 10.0f, {4u, false});
    EXPECT_EQ(onFourX.MsaaSamples, 4u);
    EXPECT_TRUE(onFourX.DrawWorldAtFullDensity);
    EXPECT_EQ(onFourX.RenderScaleMode, DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(onFourX.RenderScale, 0.75f);
}

} // namespace
