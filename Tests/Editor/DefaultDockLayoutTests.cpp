#include <gtest/gtest.h>

#include "Editor/Registries/EditorPanelRegistry.h"
#include "EditorPanelIds.h"
#include "Panels/Scribe/ScribePanel.h"
#include "UI/Layout/Docking.h"
#include "UI/Layout/EditorDockConfigParser.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIElement.h"
#include "UndoRedo/UndoRedoService.h"
#include "StagedTestPaths.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
// The shipped layout.uxml, staged next to the suite.
std::string ReadStagedLayout()
{
    std::ifstream in(TestPaths::ExecutableDirectory() / "Assets" / "UI" / "layout.uxml", std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The <DockConfig> element of a layout text under a plain root: the rest of layout.uxml holds editor chrome that
// the suite does not build.
std::string DockConfigOf(const std::string& layout)
{
    const size_t start = layout.find("<DockConfig");
    const std::string closeTag = "</DockConfig>";
    const size_t end = layout.find(closeTag, start);
    if (start == std::string::npos || end == std::string::npos)
        return {};
    return "<UIElement>" + layout.substr(start, end + closeTag.size() - start) + "</UIElement>";
}

bool ParseDockConfig(const std::string& xml, EditorUI::EditorDockConfig& config)
{
    UIRegistration::RegisterBuiltInControls();
    std::unique_ptr<UIElement> root;
    if (!UIParsing::XMLParser::ParseLayoutFromString(xml, root) || !root)
        return false;
    return EditorUI::TryParseEditorDockConfigFromDockspace(root.get(), config);
}

const DockNode* FindLeafWithTab(const DockNode* node, const std::string& panelId)
{
    if (!node)
        return nullptr;
    if (node->IsLeaf())
    {
        const std::vector<std::string>& tabs = node->GetTabs();
        return std::find(tabs.begin(), tabs.end(), panelId) != tabs.end() ? node : nullptr;
    }
    if (const DockNode* found = FindLeafWithTab(node->First(), panelId))
        return found;
    return FindLeafWithTab(node->Second(), panelId);
}

void RegisterScribePanel()
{
    // The registries are the process's; the undo service they keep outlives every test.
    static UndoRedoService registeredUndo;
    ScribePanel::Register(&registeredUndo);
}

// A dock config whose inventory declares the Inspector alone and whose one leaf holds the Inspector and `panelId`.
std::string InspectorLeafWithTab(const std::string& panelId)
{
    return R"(<UIElement>
  <DockConfig id="dock-config">
    <DockPanels>
      <DockablePanel id="Inspector" type="InspectorPanel" />
    </DockPanels>
    <DockLayout id="default">
      <DockLeafNode active="Inspector">
        <DockTabNode panel="Inspector" />
        <DockTabNode panel=")" +
           panelId + R"(" />
      </DockLeafNode>
    </DockLayout>
  </DockConfig>
</UIElement>)";
}
} // namespace

// A new user finds the Scribe panel as a tab beside the Inspector. The Inspector stays the active tab of its leaf,
// so the first view of the editor shows the Inspector as before.
TEST(DefaultDockLayout, HoldsTheScribePanelAsATabBehindTheInspector)
{
    RegisterScribePanel();
    const std::string xml = DockConfigOf(ReadStagedLayout());
    ASSERT_FALSE(xml.empty()) << "the staged layout.uxml has no <DockConfig>";

    EditorUI::EditorDockConfig config;
    ASSERT_TRUE(ParseDockConfig(xml, config)) << "the shipped default layout did not parse";
    const DockNode* leaf = FindLeafWithTab(config.defaultLayout.root.get(), EditorPanelIds::Inspector);
    ASSERT_NE(leaf, nullptr) << "the default layout has no Inspector tab";

    EXPECT_EQ(leaf->GetTabs(), (std::vector<std::string>{EditorPanelIds::Inspector, kScribePanelId}));
    EXPECT_EQ(leaf->GetActivePanelId(), EditorPanelIds::Inspector);
}

// A tab must name a panel that the inventory declares or that a feature registers; any other id refuses the layout,
// so that the editor falls back to its built-in layout and does not show an empty tab.
TEST(DefaultDockLayout, RefusesATabThatNamesNoDeclaredOrRegisteredPanel)
{
    RegisterScribePanel();

    EditorUI::EditorDockConfig registered;
    EXPECT_TRUE(ParseDockConfig(InspectorLeafWithTab(kScribePanelId), registered));
    EditorUI::EditorDockConfig unknown;
    EXPECT_FALSE(ParseDockConfig(InspectorLeafWithTab("NoSuchPanel"), unknown));
}

} // namespace GameEngine::Editor
