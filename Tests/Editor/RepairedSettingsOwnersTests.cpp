// Who keeps settings in memory and saves them as a group, or as one list, loads them again after the repair of a
// broken file. The next save would else put what the owner had before over the values of the repaired file.

#include "Editor/EditorPaths.h"
#include "Editor/Settings/SceneViewSettings.h"
#include "Editor/Settings/ScriptEditorSettings.h"
#include "Editor/Settings/SettingsFiles.h"
#include "Editor/Settings/SplineEditorSettings.h"
#include "Editor/Settings/TooltipSettings.h"
#include "Graph/NodeColorSettings.h"
#include "Panels/ColorPicker.h"
#include "ScopedEditorUserDataRoot.h"
#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"
#include "Types/StringId.h"
#include "UI/AnimationWindowSettings.h"
#include "UI/Controls/Button.h"
#include "UI/EditorSearchBars.h"
#include "UI/EditorTags.h"
#include "UI/SyntaxHighlightSettings.h"
#include "UI/ToolbarDragDrop.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{
using namespace GameEngine;
namespace fs = std::filesystem;
namespace SettingsFiles = Editor::SettingsFiles;
using nlohmann::json;

constexpr std::string_view kNotJson = "{\n  \"schemaVersion\": 1\n  \"ui\": true\n}\n";

class RepairedSettingsOwnersTests : public EditorTesting::SharedEditorEngineTest
{
  protected:
    void SetUp() override { SettingsFiles::ForgetBroken(); }
    void TearDown() override { SettingsFiles::ForgetBroken(); }

    static void Write(const fs::path& file, std::string_view text)
    {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
    }
    static json ReadJson(const fs::path& file)
    {
        std::ifstream in(file, std::ios::binary);
        return json::parse(std::string(std::istreambuf_iterator<char>(in), {}));
    }

    // The editor starts with a slip in the preferences, so nobody knows them.
    void BreakPreferences() const
    {
        SettingsFiles::ForgetBroken();
        fs::remove(m_Preferences);
        (void)Editor::OpenEditorPreferences().Load();
        Write(m_Preferences, kNotJson);
    }
    void RepairPreferences(const json& settings) const
    {
        Write(m_Preferences, settings.dump());
        EXPECT_TRUE(SettingsFiles::TryAgain().empty());
    }

    const TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("RepairedSettingsOwners")};
    const ScopedEditorUserDataRoot m_UserData{m_Folder.Path() / "UserData"};
    const fs::path m_Preferences = Editor::GetEditorGlobalPaths().preferencesFile;
};

// An owner of a group of preferences, by one of them.
struct Owner
{
    const char* Key;
    json InTheFile;
    std::function<void()> Load;
    std::function<void()> Save;
    std::function<void()> Reset; // to what the owner had, for the tests after this one
};

std::vector<Owner> AllOwners()
{
    auto& view = Editor::SceneViewSettings::Get();
    auto& spline = Editor::SplineEditorSettings::Get();
    auto& tooltip = Editor::TooltipSettings::Get();
    auto& script = Editor::ScriptEditorSettings::Get();
    auto& syntax = SyntaxHighlightSettings::Get();
    auto& animation = AnimationWindowSettings::Get();
    const auto saveSearchBars = []
    {
        EditorSearchBars::SetAccentFocusOutline(EditorSearchBars::GetAccentFocusOutline());
    };
    return {
        {"sceneView.fieldOfViewDeg", 75.0, [&view] { view.Load(); }, [&view] { view.Save(); },
         [&view, had = view.GetFieldOfViewDeg()] { view.SetFieldOfViewDeg(had); }},
        {"spline.knotSize", 2.0, [&spline] { spline.Load(); }, [&spline] { spline.Save(); },
         [&spline, had = spline.GetKnotSize()] { spline.SetKnotSize(had); }},
        {"tooltip.hoverDelaySeconds", 2.0, [&tooltip] { tooltip.Load(); }, [&tooltip] { tooltip.Save(); },
         [&tooltip, had = tooltip.GetHoverDelaySeconds()] { tooltip.SetHoverDelaySeconds(had); }},
        {"script.lineHeight", 2.0, [&script] { script.Load(); }, [&script] { script.Save(); },
         [&script, had = script.GetLineHeight()] { script.SetLineHeight(had); }},
        {"syntax.keywordColor", 0xFF112233u, [&syntax] { syntax.Load(); }, [&syntax] { syntax.Save(); },
         [&syntax, had = syntax.KeywordColor] { syntax.KeywordColor = had; }},
        {"anim.gridLineThickness", 3.0, [&animation] { animation.Load(); }, [&animation] { animation.Save(); },
         [&animation, had = animation.GridLineThickness] { animation.GridLineThickness = had; }},
        {"ui.searchBarsAtTop", false, [] { EditorSearchBars::LoadFromPreferences(); }, saveSearchBars,
         [had = EditorSearchBars::GetAtTop()] { EditorSearchBars::SetAtTop(had); }},
    };
}

TEST_F(RepairedSettingsOwnersTests, ASaveOfAGroupKeepsTheValuesOfTheRepairedFile)
{
    for (const Owner& owner : AllOwners())
    {
        SCOPED_TRACE(owner.Key);
        BreakPreferences();
        owner.Load();
        json settings;
        settings[owner.Key] = owner.InTheFile;
        RepairPreferences(settings);
        owner.Save();
        EXPECT_EQ(ReadJson(m_Preferences)[owner.Key], owner.InTheFile);
        owner.Reset();
    }
}

TEST_F(RepairedSettingsOwnersTests, ANewNodeColorKeepsThoseOfTheRepairedFile)
{
    constexpr const char* kKey = "ui.nodeGraph.nodeTypeColors";
    BreakPreferences();
    (void)NodeColorSettings::GetNodeColorArgb("Test", "Kept");
    RepairPreferences({{kKey, {{"Test:Kept", 0xFF112233u}}}});

    EXPECT_EQ(NodeColorSettings::GetNodeColorArgb("Test", "Kept"), 0xFF112233u);
    NodeColorSettings::SetNodeColorArgb("Test", "New", 0xFF445566u);
    EXPECT_EQ(ReadJson(m_Preferences)[kKey], json({{"Test:Kept", 0xFF112233u}, {"Test:New", 0xFF445566u}}));
    NodeColorSettings::ResetNodeColor("Test", "Kept");
    NodeColorSettings::ResetNodeColor("Test", "New");
}

TEST_F(RepairedSettingsOwnersTests, AnOpenColorPickerTakesThePaletteOfTheRepairedFile)
{
    constexpr const char* kKey = "colorpicker.palette";
    constexpr int kRightButton = 1;
    BreakPreferences();
    ColorPicker picker;
    RepairPreferences({{kKey, {0xFF112233u, 0xFF445566u, 0xFF778899u}}});

    // A right-click takes a color off and saves the others.
    UIElement* const palette = picker.FindById(HashStringId("colorpicker-palette"));
    ASSERT_NE(palette, nullptr);
    ASSERT_GE(palette->GetChildren().size(), 3u);
    UIElement* const second = palette->GetChildren()[1].get();
    UIEvent press{};
    press.Id = kEventMouseDown;
    press.Button = kRightButton;
    press.Target = second;
    press.CurrentTarget = second;
    second->DispatchEvent(press);

    const json saved = ReadJson(m_Preferences)[kKey];
    ASSERT_GE(saved.size(), 3u);
    EXPECT_EQ(saved[0], 0xFF112233u);
    EXPECT_EQ(saved[1], 0xFF778899u);
    EXPECT_EQ(saved[2], 0u) << "an empty place";
}

TEST_F(RepairedSettingsOwnersTests, AToolbarTakesTheOrderOfTheRepairedFile)
{
    constexpr const char* kClass = "repaired-toolbar";
    constexpr const char* kKey = "ui.test.toolbar.repaired";
    UIElement root;
    auto container = std::make_unique<UIElement>();
    UIElement* const toolbar = container.get();
    toolbar->AddClass(kClass);
    for (const char* id : {"A", "B", "C"})
    {
        auto button = std::make_unique<Button>();
        button->SetId(id);
        toolbar->AddChild(std::move(button));
    }
    root.AddChild(std::move(container));

    BreakPreferences();
    Editor::ToolbarDragDrop dragDrop;
    dragDrop.LoadButtonOrder(&root, {{kClass, kKey}});
    RepairPreferences({{kKey, {"C", "A", "B"}}});

    std::vector<std::string> ids;
    for (const auto& child : toolbar->GetChildren())
        ids.push_back(child->GetId());
    EXPECT_EQ(ids, (std::vector<std::string>{"C", "A", "B"}));
}

// Nobody knows the settings, so a page starts from the defaults and the changes that wait.
TEST_F(RepairedSettingsOwnersTests, EachTagThatWaitsForTheRepairIsInTheList)
{
    const fs::path previousRoot = EngineCore::GetInstance().GetWorkspaceRoot();
    const fs::path project = m_Folder.Path() / "Project";
    const fs::path file = project / ".Editor" / "ProjectSettings.json";
    Write(file, kNotJson);
    EngineCore::GetInstance().SetWorkspaceRoot(project);

    for (const char* name : {"Boss", "Loot"})
    {
        std::vector<EditorTagDefinition> tags = EditorTags::Load();
        tags.push_back({name, ""});
        EXPECT_TRUE(EditorTags::Save(tags));
    }
    Write(file, "{}");
    SettingsFiles::TryAgain();
    const std::vector<EditorTagDefinition> tags = EditorTags::Load();
    if (!previousRoot.empty())
        EngineCore::GetInstance().SetWorkspaceRoot(previousRoot);

    for (const char* name : {"Boss", "Loot"})
        EXPECT_EQ(std::ranges::count(tags, std::string(name), &EditorTagDefinition::Name), 1) << name;
}

} // namespace
