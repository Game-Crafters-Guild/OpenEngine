// The PlayerSettings script API through its generated table (GE_PlayerSettings_Table_v1), the
// exact calls Managed/Scripting.Bindings/Generated/PlayerSettings.g.cs makes: quality and display
// read/set/apply, presets, rows, reset, hash check, and main-thread enforcement.
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Settings/PlayerSettings.h"
#include "Engine/Settings/PlayerSettingsHost.h"
#include "Scripting/ScriptingABI.h"
#include "Scripting/ScriptsConfig.h"
#include "scripting/PlayerSettings.script.gen.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace
{

using namespace GameEngine;
namespace ScriptApi = GameEngine::Settings::Script;

const GE_PlayerSettings_Table_v1& Table()
{
    const void* table = nullptr;
    std::uint32_t size = 0;
    EXPECT_EQ(GE_PlayerSettings_GetInterface(GE_PlayerSettings_Hash, &table, &size), GE_Result_Ok);
    EXPECT_EQ(size, sizeof(GE_PlayerSettings_Table_v1));
    return *static_cast<const GE_PlayerSettings_Table_v1*>(table);
}

std::string ReadText(GE_Result(GE_CDECL* getter)(std::int32_t, char*, std::int32_t, std::int32_t*), std::int32_t index)
{
    char buffer[256] = {};
    std::int32_t length = 0;
    EXPECT_EQ(getter(index, buffer, static_cast<std::int32_t>(sizeof(buffer)), &length), GE_Result_Ok);
    return std::string(buffer, static_cast<std::size_t>(std::min<std::int32_t>(length, sizeof(buffer))));
}

std::string ReadChoiceText(GE_Result(GE_CDECL* getter)(std::int32_t, std::int32_t, char*, std::int32_t, std::int32_t*),
                           std::int32_t rowIndex, std::int32_t choiceIndex)
{
    char buffer[256] = {};
    std::int32_t length = 0;
    EXPECT_EQ(getter(rowIndex, choiceIndex, buffer, static_cast<std::int32_t>(sizeof(buffer)), &length), GE_Result_Ok);
    return std::string(buffer, static_cast<std::size_t>(std::min<std::int32_t>(length, sizeof(buffer))));
}

std::int32_t FindRowIndex(const GE_PlayerSettings_Table_v1& table, std::int32_t rowCount, std::string_view key)
{
    for (std::int32_t rowIndex = 0; rowIndex < rowCount; ++rowIndex)
    {
        if (ReadText(table.GetRowKey, rowIndex) == key)
            return rowIndex;
    }
    ADD_FAILURE() << "Row key not found: " << key;
    return -1;
}

void ExpectQualityEqual(const ScriptApi::PlayerQualitySettings& actual,
                        const ScriptApi::PlayerQualitySettings& expected)
{
    EXPECT_EQ(actual.AntiAliasing, expected.AntiAliasing);
    EXPECT_EQ(actual.MsaaSamples, expected.MsaaSamples);
    EXPECT_EQ(actual.FxaaQuality, expected.FxaaQuality);
    EXPECT_EQ(actual.RenderScaleMode, expected.RenderScaleMode);
    EXPECT_FLOAT_EQ(actual.RenderScale, expected.RenderScale);
    EXPECT_FLOAT_EQ(actual.DynamicResolutionTargetFps, expected.DynamicResolutionTargetFps);
    EXPECT_EQ(actual.DrawWorldAtFullDensity, expected.DrawWorldAtFullDensity);
    EXPECT_FLOAT_EQ(actual.LodErrorBudgetPx, expected.LodErrorBudgetPx);
    EXPECT_EQ(actual.ReflectionsLimit, expected.ReflectionsLimit);
    EXPECT_EQ(actual.AmbientOcclusionLimit, expected.AmbientOcclusionLimit);
}

void ExpectDisplayEqual(const ScriptApi::PlayerDisplaySettings& actual,
                        const ScriptApi::PlayerDisplaySettings& expected)
{
    EXPECT_EQ(actual.WindowWidth, expected.WindowWidth);
    EXPECT_EQ(actual.WindowHeight, expected.WindowHeight);
    EXPECT_EQ(actual.VerticalSync, expected.VerticalSync);
    EXPECT_EQ(actual.FrameRateLimit, expected.FrameRateLimit);
}

std::string LastScriptError()
{
    char buffer[512] = {};
    std::int32_t length = 0;
    EXPECT_EQ(GE_GetLastScriptError(buffer, static_cast<std::int32_t>(sizeof(buffer)), &length), GE_Result_Ok);
    return std::string(buffer, static_cast<std::size_t>(std::min<std::int32_t>(length, sizeof(buffer))));
}

class PlayerSettingsScriptApiTest : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (engine.IsInitialized())
            return;
        ApplicationConfig config{};
        config.Name = "PlayerSettingsScriptApiTest";
        config.Headless = true;
        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ASSERT_TRUE(engine.Initialize(config));
    }

    void SetUp() override
    {
        m_WindowWidth = 1280;
        m_WindowHeight = 720;
        m_ResizeCount = 0;
        Settings::PlayerQualitySettings shippedQuality;
        shippedQuality.AntiAliasing = Engine::Renderer::AntiAliasingMode::TAA;
        shippedQuality.MsaaSamples = 4u;
        Settings::PlayerDisplaySettings shippedDisplay{1280u, 720u};
        Settings::PlayerSettings& settings = EngineCore::GetInstance().GetPlayerSettings();
        Settings::PlayerSettingsHost::SetShippedValues(settings, shippedQuality, shippedDisplay, {4u, false});
        Settings::PlayerSettingsHost::SetTargets(settings, [this] { return BuildTargets(); });
    }

    void TearDown() override
    {
        Settings::PlayerSettingsHost::SetTargets(EngineCore::GetInstance().GetPlayerSettings(), {});
    }

    Settings::PlayerSettingsTargets BuildTargets()
    {
        Settings::PlayerSettingsTargets targets;
        targets.Renderers.push_back(&m_Renderer);
        targets.GetWindowSize = [this](int& width, int& height)
        {
            width = m_WindowWidth;
            height = m_WindowHeight;
        };
        targets.SetWindowSize = [this](int width, int height)
        {
            m_WindowWidth = width;
            m_WindowHeight = height;
            ++m_ResizeCount;
        };
        return targets;
    }

    Engine::Renderer::RenderServices m_Renderer;
    int m_WindowWidth = 1280;
    int m_WindowHeight = 720;
    int m_ResizeCount = 0;
};

TEST_F(PlayerSettingsScriptApiTest, HashMismatchRefusesInterfaceTable)
{
    const void* table = nullptr;
    std::uint32_t size = 0;
    EXPECT_EQ(GE_PlayerSettings_GetInterface(GE_PlayerSettings_Hash ^ 1ull, &table, &size), GE_Result_InvalidArg);
    EXPECT_EQ(table, nullptr);
    EXPECT_EQ(size, 0u);
    EXPECT_NE(LastScriptError().find("PlayerSettings"), std::string::npos);
}

TEST_F(PlayerSettingsScriptApiTest, QualityDisplayAndResetRoundTripEveryFieldThroughTable)
{
    const GE_PlayerSettings_Table_v1& table = Table();

    ScriptApi::PlayerQualitySettings initialQuality{};
    ASSERT_EQ(table.GetQuality(&initialQuality), GE_Result_Ok);
    EXPECT_EQ(initialQuality.AntiAliasing, ScriptApi::AntiAliasingMode::TAA);
    EXPECT_EQ(initialQuality.MsaaSamples, 4u);
    EXPECT_EQ(initialQuality.FxaaQuality, ScriptApi::FxaaQuality::Quality);
    EXPECT_EQ(initialQuality.RenderScaleMode, ScriptApi::DynamicResolutionMode::Off);
    EXPECT_FLOAT_EQ(initialQuality.RenderScale, 1.0f);
    EXPECT_FLOAT_EQ(initialQuality.DynamicResolutionTargetFps, 60.0f);
    EXPECT_FALSE(initialQuality.DrawWorldAtFullDensity);
    EXPECT_FLOAT_EQ(initialQuality.LodErrorBudgetPx, 10.0f);
    EXPECT_EQ(initialQuality.ReflectionsLimit, ScriptApi::ScreenSpaceReflectionsLimit::High);
    EXPECT_EQ(initialQuality.AmbientOcclusionLimit, ScriptApi::AmbientOcclusionLimit::High);

    ScriptApi::PlayerDisplaySettings initialDisplay{};
    ASSERT_EQ(table.GetDisplay(&initialDisplay), GE_Result_Ok);
    EXPECT_EQ(initialDisplay.WindowWidth, 1280u);
    EXPECT_EQ(initialDisplay.WindowHeight, 720u);
    EXPECT_TRUE(initialDisplay.VerticalSync);
    EXPECT_EQ(initialDisplay.FrameRateLimit, 0u);

    ScriptApi::PlayerQualitySettings quality{};
    quality.AntiAliasing = ScriptApi::AntiAliasingMode::FXAA;
    quality.MsaaSamples = 2u;
    quality.FxaaQuality = ScriptApi::FxaaQuality::Fast;
    quality.RenderScaleMode = ScriptApi::DynamicResolutionMode::Fixed;
    quality.RenderScale = 0.75f;
    quality.DynamicResolutionTargetFps = 90.0f;
    quality.DrawWorldAtFullDensity = true;
    quality.LodErrorBudgetPx = 22.5f;
    quality.ReflectionsLimit = ScriptApi::ScreenSpaceReflectionsLimit::Low;
    quality.AmbientOcclusionLimit = ScriptApi::AmbientOcclusionLimit::Medium;
    ASSERT_EQ(table.SetQuality(&quality), GE_Result_Ok);

    ScriptApi::PlayerQualitySettings stored{};
    ASSERT_EQ(table.GetQuality(&stored), GE_Result_Ok);
    EXPECT_EQ(stored.AntiAliasing, ScriptApi::AntiAliasingMode::FXAA);
    EXPECT_EQ(stored.MsaaSamples, 2u);
    EXPECT_EQ(stored.FxaaQuality, ScriptApi::FxaaQuality::Fast);
    EXPECT_EQ(stored.RenderScaleMode, ScriptApi::DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(stored.RenderScale, 0.75f);
    EXPECT_FLOAT_EQ(stored.DynamicResolutionTargetFps, 90.0f);
    EXPECT_TRUE(stored.DrawWorldAtFullDensity);
    EXPECT_FLOAT_EQ(stored.LodErrorBudgetPx, 22.5f);
    EXPECT_EQ(stored.ReflectionsLimit, ScriptApi::ScreenSpaceReflectionsLimit::Low);
    EXPECT_EQ(stored.AmbientOcclusionLimit, ScriptApi::AmbientOcclusionLimit::Medium);

    ScriptApi::PlayerDisplaySettings display{1600u, 900u, false, 60u};
    ASSERT_EQ(table.SetDisplay(&display), GE_Result_Ok);
    ScriptApi::PlayerDisplaySettings storedDisplay{};
    ASSERT_EQ(table.GetDisplay(&storedDisplay), GE_Result_Ok);
    EXPECT_EQ(storedDisplay.WindowWidth, 1600u);
    EXPECT_EQ(storedDisplay.WindowHeight, 900u);
    EXPECT_FALSE(storedDisplay.VerticalSync);
    EXPECT_EQ(storedDisplay.FrameRateLimit, 60u);

    ASSERT_EQ(table.Apply(), GE_Result_Ok);
    EXPECT_EQ(m_Renderer.GetDefaultAntiAliasingMode(), Engine::Renderer::AntiAliasingMode::FXAA);
    EXPECT_EQ(m_Renderer.GetDefaultMSAASampleCount(), 2u);
    EXPECT_EQ(m_Renderer.GetFxaaQuality(), Engine::Renderer::FxaaQuality::Fast);
    EXPECT_EQ(m_Renderer.GetDynamicResolutionMode(), Engine::Renderer::DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(m_Renderer.GetDefaultRenderScale(), 0.75f);
    EXPECT_NEAR(1000.0f / m_Renderer.GetDynamicResolutionConfig().TargetGpuMs, 90.0f, 0.05f);
    EXPECT_TRUE(EngineCore::GetInstance().GetPlayerSettings().GetQuality().DrawWorldAtFullDensity);
    EXPECT_FLOAT_EQ(m_Renderer.GetLODErrorBudgetPx(), 22.5f);
    EXPECT_EQ(m_WindowWidth, 1600);
    EXPECT_EQ(m_WindowHeight, 900);
    EXPECT_EQ(m_ResizeCount, 1);

    quality.MsaaSamples = 8u;
    ASSERT_EQ(table.SetQuality(&quality), GE_Result_Ok);
    ScriptApi::PlayerQualitySettings capped{};
    ASSERT_EQ(table.GetQuality(&capped), GE_Result_Ok);
    EXPECT_EQ(capped.MsaaSamples, 4u);

    ASSERT_EQ(table.ResetToDefaults(), GE_Result_Ok);
    ASSERT_EQ(table.Apply(), GE_Result_Ok);
    ScriptApi::PlayerQualitySettings resetQuality{};
    ASSERT_EQ(table.GetQuality(&resetQuality), GE_Result_Ok);
    ExpectQualityEqual(resetQuality, initialQuality);
    ScriptApi::PlayerDisplaySettings resetDisplay{};
    ASSERT_EQ(table.GetDisplay(&resetDisplay), GE_Result_Ok);
    ExpectDisplayEqual(resetDisplay, initialDisplay);
    EXPECT_EQ(m_WindowWidth, 1280);
    EXPECT_EQ(m_WindowHeight, 720);
    EXPECT_EQ(m_ResizeCount, 2);
}

TEST_F(PlayerSettingsScriptApiTest, PresetAndRowFunctionsHandleInRangeAndOutOfRangeCalls)
{
    const GE_PlayerSettings_Table_v1& table = Table();

    std::int32_t presetCount = 0;
    ASSERT_EQ(table.GetPresetCount(&presetCount), GE_Result_Ok);
    ASSERT_EQ(presetCount, 3);

    std::int32_t defaultPresetIndex = -1;
    ASSERT_EQ(table.GetDefaultPresetIndex(&defaultPresetIndex), GE_Result_Ok);
    EXPECT_EQ(defaultPresetIndex, 2);

    std::int32_t chosenPresetIndex = -1;
    ASSERT_EQ(table.GetChosenPresetIndex(&chosenPresetIndex), GE_Result_Ok);
    EXPECT_EQ(chosenPresetIndex, 2);

    EXPECT_EQ(ReadText(table.GetPresetName, 0), "Low");
    EXPECT_EQ(ReadText(table.GetPresetName, 1), "Medium");
    EXPECT_EQ(ReadText(table.GetPresetName, 2), "High");
    EXPECT_EQ(ReadText(table.GetPresetName, -1), "");
    EXPECT_EQ(ReadText(table.GetPresetName, presetCount), "");

    ScriptApi::PlayerQualitySettings mediumPreset{};
    std::uint8_t foundPreset = 0;
    ASSERT_EQ(table.TryGetPresetQuality(1, &mediumPreset, &foundPreset), GE_Result_Ok);
    EXPECT_EQ(foundPreset, 1u);
    EXPECT_EQ(mediumPreset.AntiAliasing, ScriptApi::AntiAliasingMode::TAA);
    EXPECT_EQ(mediumPreset.MsaaSamples, 4u);
    EXPECT_EQ(mediumPreset.FxaaQuality, ScriptApi::FxaaQuality::Quality);
    EXPECT_EQ(mediumPreset.RenderScaleMode, ScriptApi::DynamicResolutionMode::Fixed);
    EXPECT_FLOAT_EQ(mediumPreset.RenderScale, 0.85f);
    EXPECT_FLOAT_EQ(mediumPreset.DynamicResolutionTargetFps, 60.0f);
    EXPECT_FALSE(mediumPreset.DrawWorldAtFullDensity);
    EXPECT_FLOAT_EQ(mediumPreset.LodErrorBudgetPx, 14.0f);

    ScriptApi::PlayerQualitySettings missingPreset{};
    ASSERT_EQ(table.TryGetPresetQuality(-1, &missingPreset, &foundPreset), GE_Result_Ok);
    EXPECT_EQ(foundPreset, 0u);
    ASSERT_EQ(table.TryGetPresetQuality(presetCount, &missingPreset, &foundPreset), GE_Result_Ok);
    EXPECT_EQ(foundPreset, 0u);

    std::uint8_t chose = 0;
    ASSERT_EQ(table.ChoosePreset(1, &chose), GE_Result_Ok);
    EXPECT_EQ(chose, 1u);
    ASSERT_EQ(table.GetChosenPresetIndex(&chosenPresetIndex), GE_Result_Ok);
    EXPECT_EQ(chosenPresetIndex, 1);

    ASSERT_EQ(table.ChoosePreset(-1, &chose), GE_Result_Ok);
    EXPECT_EQ(chose, 0u);
    ASSERT_EQ(table.ChoosePreset(presetCount, &chose), GE_Result_Ok);
    EXPECT_EQ(chose, 0u);
    ASSERT_EQ(table.GetChosenPresetIndex(&chosenPresetIndex), GE_Result_Ok);
    EXPECT_EQ(chosenPresetIndex, 1);

    std::int32_t rowCount = 0;
    ASSERT_EQ(table.GetRows(nullptr, 0, &rowCount), GE_Result_Ok);
    ASSERT_EQ(rowCount, 14);

    ScriptApi::PlayerSettingRowInfo shortRows[2] = {};
    std::int32_t shortWritten = 0;
    ASSERT_EQ(table.GetRows(shortRows, 2, &shortWritten), GE_Result_Ok);
    EXPECT_EQ(shortWritten, rowCount);
    EXPECT_EQ(shortRows[0].Index, 0);
    EXPECT_EQ(shortRows[1].Index, 1);

    std::vector<ScriptApi::PlayerSettingRowInfo> rows(static_cast<std::size_t>(rowCount));
    std::int32_t writtenCount = 0;
    ASSERT_EQ(table.GetRows(rows.data(), rowCount, &writtenCount), GE_Result_Ok);
    EXPECT_EQ(writtenCount, rowCount);

    const std::int32_t antiAliasingRow = FindRowIndex(table, rowCount, "antiAliasing");
    const std::int32_t msaaRow = FindRowIndex(table, rowCount, "msaaSamples");
    const std::int32_t renderScaleRow = FindRowIndex(table, rowCount, "renderScale");
    const std::int32_t lodRow = FindRowIndex(table, rowCount, "lodErrorBudgetPx");
    const std::int32_t windowWidthRow = FindRowIndex(table, rowCount, "windowWidth");
    ASSERT_GE(antiAliasingRow, 0);
    ASSERT_GE(msaaRow, 0);
    ASSERT_GE(renderScaleRow, 0);
    ASSERT_GE(lodRow, 0);
    ASSERT_GE(windowWidthRow, 0);

    EXPECT_EQ(rows[static_cast<std::size_t>(antiAliasingRow)].Record, ScriptApi::PlayerSettingRecord::Quality);
    EXPECT_EQ(rows[static_cast<std::size_t>(antiAliasingRow)].Kind, ScriptApi::PlayerSettingKind::Choice);
    EXPECT_EQ(rows[static_cast<std::size_t>(antiAliasingRow)].ChoiceCount, 6);
    EXPECT_EQ(rows[static_cast<std::size_t>(renderScaleRow)].Kind, ScriptApi::PlayerSettingKind::Range);
    EXPECT_EQ(rows[static_cast<std::size_t>(renderScaleRow)].Unit, ScriptApi::PlayerSettingUnit::Percent);
    EXPECT_DOUBLE_EQ(rows[static_cast<std::size_t>(renderScaleRow)].Min, 25.0);
    EXPECT_DOUBLE_EQ(rows[static_cast<std::size_t>(renderScaleRow)].Max, 200.0);
    EXPECT_DOUBLE_EQ(rows[static_cast<std::size_t>(renderScaleRow)].Step, 1.0);
    EXPECT_EQ(rows[static_cast<std::size_t>(windowWidthRow)].Record, ScriptApi::PlayerSettingRecord::Display);
    EXPECT_EQ(rows[static_cast<std::size_t>(windowWidthRow)].Unit, ScriptApi::PlayerSettingUnit::ScreenCoordinates);

    EXPECT_EQ(ReadText(table.GetRowKey, antiAliasingRow), "antiAliasing");
    EXPECT_EQ(ReadText(table.GetRowKey, -1), "");
    EXPECT_EQ(ReadText(table.GetRowKey, rowCount), "");

    EXPECT_EQ(ReadText(table.GetRowLabel, antiAliasingRow), "Anti-aliasing");
    EXPECT_EQ(ReadText(table.GetRowLabel, -1), "");
    EXPECT_EQ(ReadText(table.GetRowLabel, rowCount), "");

    EXPECT_FALSE(ReadText(table.GetRowDescription, antiAliasingRow).empty());
    EXPECT_EQ(ReadText(table.GetRowDescription, -1), "");
    EXPECT_EQ(ReadText(table.GetRowDescription, rowCount), "");

    std::int32_t choiceValue = -1;
    ASSERT_EQ(table.GetRowChoiceValue(antiAliasingRow, 0, &choiceValue), GE_Result_Ok);
    EXPECT_EQ(choiceValue, static_cast<std::int32_t>(ScriptApi::AntiAliasingMode::Off));
    ASSERT_EQ(table.GetRowChoiceValue(antiAliasingRow, 5, &choiceValue), GE_Result_Ok);
    EXPECT_EQ(choiceValue, static_cast<std::int32_t>(ScriptApi::AntiAliasingMode::TemporalFXAA));
    ASSERT_EQ(table.GetRowChoiceValue(msaaRow, 2, &choiceValue), GE_Result_Ok);
    EXPECT_EQ(choiceValue, 4);
    ASSERT_EQ(table.GetRowChoiceValue(-1, 0, &choiceValue), GE_Result_Ok);
    EXPECT_EQ(choiceValue, 0);
    ASSERT_EQ(table.GetRowChoiceValue(rowCount, 0, &choiceValue), GE_Result_Ok);
    EXPECT_EQ(choiceValue, 0);
    ASSERT_EQ(table.GetRowChoiceValue(antiAliasingRow, -1, &choiceValue), GE_Result_Ok);
    EXPECT_EQ(choiceValue, 0);
    ASSERT_EQ(table.GetRowChoiceValue(antiAliasingRow, 6, &choiceValue), GE_Result_Ok);
    EXPECT_EQ(choiceValue, 0);
    ASSERT_EQ(table.GetRowChoiceValue(renderScaleRow, 0, &choiceValue), GE_Result_Ok);
    EXPECT_EQ(choiceValue, 0);

    EXPECT_EQ(ReadChoiceText(table.GetRowChoiceLabel, antiAliasingRow, 0), "Off");
    EXPECT_EQ(ReadChoiceText(table.GetRowChoiceLabel, antiAliasingRow, 5), "Temporal FXAA");
    EXPECT_EQ(ReadChoiceText(table.GetRowChoiceLabel, msaaRow, 2), "4x");
    EXPECT_EQ(ReadChoiceText(table.GetRowChoiceLabel, -1, 0), "");
    EXPECT_EQ(ReadChoiceText(table.GetRowChoiceLabel, rowCount, 0), "");
    EXPECT_EQ(ReadChoiceText(table.GetRowChoiceLabel, antiAliasingRow, -1), "");
    EXPECT_EQ(ReadChoiceText(table.GetRowChoiceLabel, antiAliasingRow, 6), "");
    EXPECT_EQ(ReadChoiceText(table.GetRowChoiceLabel, renderScaleRow, 0), "");

    ScriptApi::PlayerQualitySettings draftQuality{};
    ASSERT_EQ(table.GetQuality(&draftQuality), GE_Result_Ok);
    std::uint8_t inEffect = 0;
    ASSERT_EQ(table.IsRowInEffect(antiAliasingRow, &draftQuality, &inEffect), GE_Result_Ok);
    EXPECT_EQ(inEffect, 1u);
    ASSERT_EQ(table.IsRowInEffect(msaaRow, &draftQuality, &inEffect), GE_Result_Ok);
    EXPECT_EQ(inEffect, 0u);
    draftQuality.AntiAliasing = ScriptApi::AntiAliasingMode::MSAA;
    ASSERT_EQ(table.IsRowInEffect(msaaRow, &draftQuality, &inEffect), GE_Result_Ok);
    EXPECT_EQ(inEffect, 1u);
    ASSERT_EQ(table.IsRowInEffect(-1, &draftQuality, &inEffect), GE_Result_Ok);
    EXPECT_EQ(inEffect, 0u);
    ASSERT_EQ(table.IsRowInEffect(rowCount, &draftQuality, &inEffect), GE_Result_Ok);
    EXPECT_EQ(inEffect, 0u);

    std::uint8_t overridden = 0;
    ASSERT_EQ(table.IsRowOverridden(lodRow, &overridden), GE_Result_Ok);
    EXPECT_EQ(overridden, 0u);
    ScriptApi::PlayerQualitySettings editedQuality{};
    ASSERT_EQ(table.GetQuality(&editedQuality), GE_Result_Ok);
    editedQuality.MsaaSamples = 1u;
    ASSERT_EQ(table.SetQuality(&editedQuality), GE_Result_Ok);
    ASSERT_EQ(table.IsRowOverridden(msaaRow, &overridden), GE_Result_Ok);
    EXPECT_EQ(overridden, 0u);
    editedQuality.LodErrorBudgetPx = 40.0f;
    ASSERT_EQ(table.SetQuality(&editedQuality), GE_Result_Ok);
    ASSERT_EQ(table.IsRowOverridden(lodRow, &overridden), GE_Result_Ok);
    EXPECT_EQ(overridden, 1u);
    ASSERT_EQ(table.IsRowOverridden(-1, &overridden), GE_Result_Ok);
    EXPECT_EQ(overridden, 0u);
    ASSERT_EQ(table.IsRowOverridden(rowCount, &overridden), GE_Result_Ok);
    EXPECT_EQ(overridden, 0u);

    ScriptApi::PlayerQualitySettings rowQuality{};
    rowQuality.RenderScale = 0.75f;
    ScriptApi::PlayerDisplaySettings rowDisplay{1600u, 900u};
    double rowValue = -1.0;
    ASSERT_EQ(table.ReadRowValue(renderScaleRow, &rowQuality, &rowDisplay, &rowValue), GE_Result_Ok);
    EXPECT_DOUBLE_EQ(rowValue, 75.0);
    ASSERT_EQ(table.ReadRowValue(windowWidthRow, &rowQuality, &rowDisplay, &rowValue), GE_Result_Ok);
    EXPECT_DOUBLE_EQ(rowValue, 1600.0);
    ASSERT_EQ(table.ReadRowValue(-1, &rowQuality, &rowDisplay, &rowValue), GE_Result_Ok);
    EXPECT_DOUBLE_EQ(rowValue, 0.0);
    ASSERT_EQ(table.ReadRowValue(rowCount, &rowQuality, &rowDisplay, &rowValue), GE_Result_Ok);
    EXPECT_DOUBLE_EQ(rowValue, 0.0);

    ScriptApi::PlayerQualitySettings writtenQuality{};
    ASSERT_EQ(table.WriteQualityRow(antiAliasingRow, &rowQuality,
                                    static_cast<double>(ScriptApi::AntiAliasingMode::MSAA), &writtenQuality),
              GE_Result_Ok);
    EXPECT_EQ(writtenQuality.AntiAliasing, ScriptApi::AntiAliasingMode::MSAA);
    EXPECT_FLOAT_EQ(writtenQuality.RenderScale, 0.75f);

    ScriptApi::PlayerQualitySettings scaledQuality{};
    ASSERT_EQ(table.WriteQualityRow(renderScaleRow, &writtenQuality, 65.0, &scaledQuality), GE_Result_Ok);
    EXPECT_FLOAT_EQ(scaledQuality.RenderScale, 0.65f);
    EXPECT_EQ(scaledQuality.AntiAliasing, ScriptApi::AntiAliasingMode::MSAA);

    ScriptApi::PlayerQualitySettings unchangedQuality{};
    ASSERT_EQ(table.WriteQualityRow(-1, &scaledQuality, 50.0, &unchangedQuality), GE_Result_Ok);
    ExpectQualityEqual(unchangedQuality, scaledQuality);
    ASSERT_EQ(table.WriteQualityRow(rowCount, &scaledQuality, 50.0, &unchangedQuality), GE_Result_Ok);
    ExpectQualityEqual(unchangedQuality, scaledQuality);
    ASSERT_EQ(table.WriteQualityRow(windowWidthRow, &scaledQuality, 1920.0, &unchangedQuality), GE_Result_Ok);
    ExpectQualityEqual(unchangedQuality, scaledQuality);

    ScriptApi::PlayerDisplaySettings writtenDisplay{};
    ASSERT_EQ(table.WriteDisplayRow(windowWidthRow, &rowDisplay, 1440.0, &writtenDisplay), GE_Result_Ok);
    EXPECT_EQ(writtenDisplay.WindowWidth, 1440u);
    EXPECT_EQ(writtenDisplay.WindowHeight, 900u);

    ScriptApi::PlayerDisplaySettings unchangedDisplay{};
    ASSERT_EQ(table.WriteDisplayRow(-1, &writtenDisplay, 800.0, &unchangedDisplay), GE_Result_Ok);
    ExpectDisplayEqual(unchangedDisplay, writtenDisplay);
    ASSERT_EQ(table.WriteDisplayRow(rowCount, &writtenDisplay, 800.0, &unchangedDisplay), GE_Result_Ok);
    ExpectDisplayEqual(unchangedDisplay, writtenDisplay);
    ASSERT_EQ(table.WriteDisplayRow(antiAliasingRow, &writtenDisplay, 0.0, &unchangedDisplay), GE_Result_Ok);
    ExpectDisplayEqual(unchangedDisplay, writtenDisplay);
}

TEST_F(PlayerSettingsScriptApiTest, OffMainThreadCallIsRefused)
{
    const GE_PlayerSettings_Table_v1& table = Table();
    GE_Result workerResult = GE_Result_Ok;
    std::string workerError;
    std::thread worker(
        [&table, &workerResult, &workerError]
        {
            ScriptApi::PlayerQualitySettings quality{};
            workerResult = table.GetQuality(&quality);
            workerError = LastScriptError();
        });
    worker.join();
    EXPECT_EQ(workerResult, GE_Result_Fail);
    EXPECT_NE(workerError.find("off the main thread"), std::string::npos) << workerError;
}

} // namespace
