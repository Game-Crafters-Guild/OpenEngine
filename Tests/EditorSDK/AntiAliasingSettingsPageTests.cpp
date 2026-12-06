#include "Editor/Settings/Render/RenderProjectSettings.h"

#include "../TestTempDir.h"
#include "Core/Engine.h"
#include "Editor/Settings/DynamicResolutionProjectSettings.h"
#include "Editor/Settings/EditorSettingsRegistry.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine;
using Field = Editor::SettingsFieldDescriptor;
using Options = std::vector<std::pair<std::string, std::string>>;

// The rows of the page. No row has a tooltip or an editor-preferences key:
// every row saves to the project file.
struct ExpectedRow
{
    std::string Label;
    std::string SearchKeywords; // words the settings search must find the row by; empty for none
    Options DropdownOptions;    // stored value, shown label; empty for a slider
    float Min = 0.0f;
    float Max = 0.0f;
    float Step = 0.0f;
    std::string ShownInMode;      // the Anti-Aliasing value that shows the row; empty for any value
    std::string ShownInScaleMode; // the Render Scale Mode value that shows the row; empty for any value
    bool IsToggle = false;        // an On and Off row, which defaults to Off
};

constexpr size_t kModeRow = 0;
constexpr size_t kScaleModeRow = 5;
constexpr size_t kFullDensityRow = 7;

// MSAA Samples lists 2x to 8x here: no device is open, so no device cap applies.
const std::vector<ExpectedRow> kExpectedRows = {
    {"Anti-Aliasing",
     "scene view anti aliasing taa msaa fxaa temporal two-frame smaa ssaa supersample multisample off 4x 2x",
     {{"off", "Off"}, {"msaa", "MSAA"}, {"taa", "TAA"}, {"fxaa", "FXAA"}, {"smaa", "SMAA"}, {"ssaa", "SSAA"}}},
    {"MSAA Samples", "scene view multisample anti aliasing msaa samples 2x 4x 8x",
     {{"2", "2x"}, {"4", "4x"}, {"8", "8x"}}, 0.0f, 0.0f, 0.0f, "msaa"},
    {"FXAA Quality", "scene view fxaa quality fast anti aliasing", {{"quality", "Quality"}, {"fast", "Fast"}},
     0.0f, 0.0f, 0.0f, "fxaa"},
    {"FXAA Frames", "scene view fxaa frames single two temporal anti aliasing",
     {{"single", "Single-frame"}, {"two", "Two-frame (temporal)"}}, 0.0f, 0.0f, 0.0f, "fxaa"},
    {"SSAA Scale", "ssaa supersampling scale 1.25x 1.5x 2x anti aliasing",
     {{"1.25", "1.25x"}, {"1.5", "1.5x"}, {"2", "2x"}}, 0.0f, 0.0f, 0.0f, "ssaa"},
    {"Render Scale Mode", "",
     {{"off", "Native (1.0)"}, {"fixed", "Fixed scale"}, {"dynamic", "Dynamic (hold target FPS)"}}},
    {"Render Scale", "render scale supersampling ssaa upscale downsample internal resolution taau", {}, 0.5f,
     2.0f, 0.01f},
    {"Full sharpness on high-density screens", "high density retina hidpi", {}, 0.0f, 0.0f, 0.0f, "", "", true},
    {"Dynamic Target FPS", "", {}, Editor::kMinDrsTargetFps, Editor::kMaxDrsTargetFps, 1.0f, "", "dynamic"},
};

// A row with no condition always shows.
bool IsShown(const Field& field)
{
    return !field.IsVisible || field.IsVisible();
}

bool ShowsIn(const ExpectedRow& row, const std::string& mode, const std::string& scaleMode)
{
    return (row.ShownInMode.empty() || row.ShownInMode == mode) &&
           (row.ShownInScaleMode.empty() || row.ShownInScaleMode == scaleMode);
}

std::string ShownValue(const Editor::SettingsCategoryDescriptor& page, size_t row)
{
    return std::get<Field::DropdownField>(page.Fields[row].Control).Get();
}

void ExpectOnlyTheRowsOfTheModesShown(const Editor::SettingsCategoryDescriptor& page)
{
    const std::string mode = ShownValue(page, kModeRow);
    const std::string scaleMode = ShownValue(page, kScaleModeRow);
    for (size_t i = 0; i < kExpectedRows.size(); ++i)
    {
        EXPECT_EQ(IsShown(page.Fields[i]), ShowsIn(kExpectedRows[i], mode, scaleMode))
            << kExpectedRows[i].Label << " (mode " << mode << ", render scale mode " << scaleMode << ")";
    }
}

TEST(AntiAliasingSettingsPageTest, EveryRowHasItsLabelOptionsRangeAndSearchWords)
{
    Editor::RegisterAntiAliasingSettingsCategory({});
    Editor::SettingsCategoryDescriptor page;
    ASSERT_TRUE(Editor::EditorSettingsRegistry::Get().TryGet("antiAliasing", page));
    EXPECT_EQ(page.Group, Editor::SettingsCategoryGroup::ProjectSettings);
    ASSERT_EQ(page.Fields.size(), kExpectedRows.size());
    ASSERT_TRUE(page.PrepareFields);
    page.PrepareFields(page);
    ExpectOnlyTheRowsOfTheModesShown(page);

    for (size_t i = 0; i < kExpectedRows.size(); ++i)
    {
        const Field& field = page.Fields[i];
        const ExpectedRow& expected = kExpectedRows[i];
        SCOPED_TRACE(expected.Label);
        EXPECT_EQ(field.Label, expected.Label);
        EXPECT_TRUE(field.Tooltip.empty());
        EXPECT_TRUE(field.PrefKey.empty());
        EXPECT_FALSE(field.SectionDescription.empty()) << "each row has its info card";
        EXPECT_EQ(static_cast<bool>(field.IsVisible), !expected.ShownInMode.empty() || !expected.ShownInScaleMode.empty());
        EXPECT_NE(field.SearchKeywords.find(expected.SearchKeywords), std::string::npos)
            << "the settings search must find the row by these words";

        if (const auto* dropdown = std::get_if<Field::DropdownField>(&field.Control))
        {
            ASSERT_TRUE(dropdown->OptionsProvider);
            Options shown;
            for (const auto& option : dropdown->OptionsProvider())
                shown.emplace_back(option.Value, option.Label);
            EXPECT_EQ(shown, expected.DropdownOptions);
            continue;
        }
        if (const auto* toggle = std::get_if<Field::ToggleField>(&field.Control))
        {
            EXPECT_TRUE(expected.IsToggle);
            EXPECT_FALSE(toggle->DefaultValue);
            continue;
        }
        EXPECT_FALSE(expected.IsToggle);
        const auto* slider = std::get_if<Field::SliderField>(&field.Control);
        ASSERT_NE(slider, nullptr);
        EXPECT_TRUE(expected.DropdownOptions.empty());
        EXPECT_EQ(slider->MinValue, expected.Min);
        EXPECT_EQ(slider->MaxValue, expected.Max);
        EXPECT_EQ(slider->Step, expected.Step);
        EXPECT_TRUE(slider->Preview) << "a drag must preview only; the release saves the project file";
    }
}

// The page saves to a project file, so each test gets its own workspace root.
class AntiAliasingSettingsPageModeTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_PreviousRoot = EngineCore::GetInstance().GetWorkspaceRoot();
        std::filesystem::create_directories(m_Workspace.Path() / ".Editor");
        EngineCore::GetInstance().SetWorkspaceRoot(m_Workspace.Path());
    }

    void TearDown() override { EngineCore::GetInstance().SetWorkspaceRoot(m_PreviousRoot); }

    TestUtils::ScopedTempDir m_Workspace{TestUtils::MakeUniqueTempDirectory("ge_aa_settings_page")};
    std::filesystem::path m_PreviousRoot;
};

TEST_F(AntiAliasingSettingsPageModeTest, PickingAModeShowsOnlyTheRowsOfThatMode)
{
    Editor::RegisterAntiAliasingSettingsCategory({});
    Editor::SettingsCategoryDescriptor page;
    ASSERT_TRUE(Editor::EditorSettingsRegistry::Get().TryGet("antiAliasing", page));
    ASSERT_EQ(page.Fields.size(), kExpectedRows.size());
    page.PrepareFields(page);
    const auto& modeRow = std::get<Field::DropdownField>(page.Fields[kModeRow].Control);
    const auto& scaleModeRow = std::get<Field::DropdownField>(page.Fields[kScaleModeRow].Control);

    for (const std::string mode : {"msaa", "fxaa", "ssaa", "taa", "smaa", "off", "msaa"})
    {
        SCOPED_TRACE("picked " + mode);
        modeRow.Set(mode);
        ASSERT_EQ(modeRow.Get(), mode) << "the pick must reach the project file";
        ExpectOnlyTheRowsOfTheModesShown(page);
    }
    for (const std::string scaleMode : {"dynamic", "fixed", "off", "dynamic"})
    {
        SCOPED_TRACE("picked render scale mode " + scaleMode);
        scaleModeRow.Set(scaleMode);
        ASSERT_EQ(scaleModeRow.Get(), scaleMode) << "the pick must reach the project file";
        ExpectOnlyTheRowsOfTheModesShown(page);
    }

    // SSAA saves the Fixed render scale mode, so Dynamic Target FPS hides.
    modeRow.Set("ssaa");
    ASSERT_EQ(scaleModeRow.Get(), "fixed");
    EXPECT_FALSE(IsShown(page.Fields.back())) << kExpectedRows.back().Label;
}

// The project key the full-density row writes, read from the project file.
bool StoredFullDensity(const std::filesystem::path& workspace)
{
    std::ifstream in(workspace / ".Editor" / "ProjectSettings.json");
    return nlohmann::json::parse(in).at("rendering").at("drawWorldAtFullDensity").get<bool>();
}

TEST_F(AntiAliasingSettingsPageModeTest, TheFullDensityRowSavesTheProjectKeyAndAppliesEachEdit)
{
    int applyCount = 0;
    Editor::RegisterAntiAliasingSettingsCategory([&applyCount]() { ++applyCount; });
    Editor::SettingsCategoryDescriptor page;
    ASSERT_TRUE(Editor::EditorSettingsRegistry::Get().TryGet("antiAliasing", page));
    // The registry outlives this test: drop the callback that points at applyCount.
    Editor::RegisterAntiAliasingSettingsCategory({});
    ASSERT_EQ(page.Fields.size(), kExpectedRows.size());
    const auto& fullDensity = std::get<Field::ToggleField>(page.Fields[kFullDensityRow].Control);
    EXPECT_FALSE(fullDensity.Get()) << "a project without the key reads as Off";

    fullDensity.Set(true);
    EXPECT_TRUE(StoredFullDensity(m_Workspace.Path()));
    EXPECT_TRUE(fullDensity.Get());
    EXPECT_EQ(applyCount, 1) << "a saved edit must reach the live renderers";

    fullDensity.Set(false);
    EXPECT_FALSE(StoredFullDensity(m_Workspace.Path()));
    EXPECT_FALSE(fullDensity.Get());
    EXPECT_EQ(applyCount, 2);
}
} // namespace
