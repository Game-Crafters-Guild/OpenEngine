// The Inspector's Ship in builds row: what it shows for a selection (an asset's own rule, or the
// folder rule it inherits and where that comes from), and the undoable write that sets or clears
// an asset's asset database key or a folder's record in the asset database.

#include "Inspectors/ShipRules/SetShipRuleCommand.h"
#include "Inspectors/ShipRules/ShipRuleRow.h"
#include "Inspectors/ShipRules/ShipRuleSelection.h"

#include "AssetDatabase/AssetRecord.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "InspectorLayoutFixture.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Foldout.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"

#include "../TestTempDir.h"
#include "SharedEditorEngineTest.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Editor;
namespace fs = std::filesystem;

namespace
{

void WriteTextFile(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
}

} // namespace

class ShipRuleRowTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        // A mount with its own store: an asset's rule is a kv key there, as in a project.
        s_Project = TestUtils::MakeUniqueTempDirectory("ship_rule_row");
        s_Root = s_Project / "Assets";
        WriteTextFile(s_Root / "Data" / "units.json", "{}");
        WriteTextFile(s_Root / "Data" / "maps.json", "{}");
        AssetSourceDesc source{};
        source.Alias = "shiprulerow";
        source.Root = s_Root;
        source.AuthoritativeDbFile = s_Project / "AssetDatabase.assetdb";
        source.RegisterFileWatcher = false;
        ASSERT_TRUE(engine.GetAssetManager().RegisterSource(source));
        ASSERT_TRUE(Registry().SetSourceFolderShipRule(source.Alias, "Data", "always"));
        for (const char* file : {"units.json", "maps.json"})
            ASSERT_FALSE(engine.GetAssetManager().ResolveAssetGuid(s_Root / "Data" / file).IsNull()) << file;
    }

    static void TearDownTestSuite()
    {
        for (const char* alias : {"shiprulerow", "shiprulerowinner", "shiprulerownested"})
            EditorTesting::UnmountAssetSource(alias);
        std::error_code ec;
        fs::remove_all(s_Project, ec);
    }

    static AssetRegistry& Registry() { return EngineCore::GetInstance().GetAssetManager().GetRegistry(); }

    static ShipRuleSelection::State Describe(const std::vector<fs::path>& paths)
    {
        ShipRuleSelection selection;
        EXPECT_TRUE(ShipRuleSelection::TryRead(EngineCore::GetInstance().GetAssetManager(), s_Root, paths, selection));
        return selection.Describe();
    }

    static bool TryGetOwnRule(const fs::path& asset, std::string& outStored)
    {
        return Registry().TryGetMetaValue(asset, std::string(ShipRules::kAssetMetaKey), outStored);
    }

    static bool TryGetFolderRule(const std::string& folder, std::string& outStored)
    {
        for (const AssetDatabase::FolderShipRuleRecord& record : Registry().ListSourceFolderShipRules("shiprulerow"))
        {
            if (record.folder == folder)
            {
                outStored = record.ship;
                return true;
            }
        }
        return false;
    }

    static fs::path s_Project;
    static fs::path s_Root;
};

fs::path ShipRuleRowTests::s_Project;
fs::path ShipRuleRowTests::s_Root;

TEST_F(ShipRuleRowTests, AnAssetSetHereWritesItsKeyAndUndoLeavesNoKey)
{
    const fs::path units = s_Root / "Data" / "units.json";
    ShipRuleSelection::State state = Describe({units});
    EXPECT_EQ(state.SelectedIndex, -1);
    EXPECT_EQ(state.NoSelectionText, "Always (from Data/)");
    EXPECT_FALSE(state.AnyOwn);

    SetShipRuleCommand setNever({units}, ShipRule::Never, nullptr);
    setNever.Do();
    std::string stored;
    ASSERT_TRUE(TryGetOwnRule(units, stored));
    EXPECT_EQ(stored, "never");
    state = Describe({units});
    EXPECT_EQ(state.SelectedIndex, 2);
    EXPECT_EQ(state.Caption, "Set here. Folder Data/ says Always.");
    EXPECT_TRUE(state.AnyOwn);

    // No rule before the command is no key after its undo, not an empty value.
    setNever.Undo();
    EXPECT_FALSE(TryGetOwnRule(units, stored)) << stored;
    EXPECT_EQ(Describe({units}).NoSelectionText, "Always (from Data/)");

    setNever.Redo();
    SetShipRuleCommand clear({units}, std::nullopt, nullptr);
    clear.Do();
    EXPECT_FALSE(TryGetOwnRule(units, stored)) << stored;
    clear.Undo();
    ASSERT_TRUE(TryGetOwnRule(units, stored));
    EXPECT_EQ(stored, "never");
    setNever.Undo();
}

TEST_F(ShipRuleRowTests, AFileMadeThisSessionHasARow)
{
    // The fixture's mount has no file watcher, so the registry does not hold the new file.
    const fs::path made = s_Root / "Loose" / "made_now.json";
    WriteTextFile(made, "{}");
    ASSERT_TRUE(Registry().GetAssetGUID(made).IsNull());
    EXPECT_EQ(Describe({made}).NoSelectionText, "Inferred (default)");
    EXPECT_FALSE(Registry().GetAssetGUID(made).IsNull());
}

TEST_F(ShipRuleRowTests, AFolderRuleIsItsRecordAndUndoAndRedoOfAClearRestoreIt)
{
    const fs::path data = s_Root / "Data";
    ShipRuleSelection::State state = Describe({data});
    EXPECT_EQ(state.SelectedIndex, 1);
    EXPECT_EQ(state.Caption, "Set here. The default is Inferred.");

    SetShipRuleCommand clear({data}, std::nullopt, nullptr);
    clear.Do();
    std::string stored;
    EXPECT_FALSE(TryGetFolderRule("Data", stored)) << stored;
    EXPECT_EQ(Describe({data / "units.json"}).NoSelectionText, "Inferred (default)");
    clear.Undo();
    ASSERT_TRUE(TryGetFolderRule("Data", stored));
    EXPECT_EQ(stored, "always");
    clear.Redo();
    EXPECT_FALSE(TryGetFolderRule("Data", stored)) << stored;
    clear.Undo();
    EXPECT_EQ(Describe({data / "units.json"}).NoSelectionText, "Always (from Data/)");
}

TEST_F(ShipRuleRowTests, AMixedSelectionCountsEachRuleAndSetsAllInOneStep)
{
    const std::vector<fs::path> both = {s_Root / "Data" / "units.json", s_Root / "Data" / "maps.json"};
    SetShipRuleCommand setNever({both[0]}, ShipRule::Never, nullptr);
    setNever.Do();
    ShipRuleSelection::State state = Describe(both);
    EXPECT_EQ(state.NoSelectionText, "Mixed");
    EXPECT_EQ(state.Caption, "1 Always, 1 Never.");

    SetShipRuleCommand setAlways(both, ShipRule::Always, nullptr);
    setAlways.Do();
    EXPECT_EQ(Describe(both).SelectedIndex, 1);
    setAlways.Undo();
    std::string stored;
    ASSERT_TRUE(TryGetOwnRule(both[0], stored));
    EXPECT_EQ(stored, "never");
    EXPECT_FALSE(TryGetOwnRule(both[1], stored)) << stored;
    setNever.Undo();
}

// Undo writes back the folder record as it was stored, also the letter case of the folder.
TEST_F(ShipRuleRowTests, UndoOfASetKeepsTheStoredSpellingOfTheFolder)
{
    fs::create_directories(s_Root / "Spelled");
    ASSERT_TRUE(Registry().SetSourceFolderShipRule("shiprulerow", "spelled", "always"));
    SetShipRuleCommand setNever({s_Root / "Spelled"}, ShipRule::Never, nullptr);
    setNever.Do();
    setNever.Undo();
    bool found = false;
    for (const AssetDatabase::FolderShipRuleRecord& record : Registry().ListSourceFolderShipRules("shiprulerow"))
    {
        if (record.ship != "always" || (record.folder != "spelled" && record.folder != "Spelled"))
            continue;
        found = true;
        EXPECT_EQ(record.folder, "spelled");
    }
    EXPECT_TRUE(found);
    ASSERT_TRUE(Registry().ClearSourceFolderShipRule("shiprulerow", "spelled"));
}

// The row reads a folder rule by its UTF-8 path, so a folder name that is not ASCII gives its rule.
TEST_F(ShipRuleRowTests, AFolderWithANameThatIsNotAsciiAndAnAssetInItShowTheFolderRule)
{
    const fs::path folder(u8"\u4E2D");
    const std::string folderName = PathToUtf8(folder);
    const fs::path asset = s_Root / folder / "wall.json";
    WriteTextFile(asset, "{}");
    // A folder with no rule: undo of the set leaves no record.
    SetShipRuleCommand setNever({s_Root / folder}, ShipRule::Never, nullptr);
    setNever.Do();
    std::string stored;
    ASSERT_TRUE(TryGetFolderRule(folderName, stored));
    EXPECT_EQ(stored, "never");
    EXPECT_EQ(Describe({s_Root / folder}).SelectedIndex, 2);
#if defined(_WIN32)
    setNever.Undo();
    GTEST_SKIP() << "asset registration converts paths through the code page (#4246)";
#else
    EXPECT_EQ(Describe({asset}).NoSelectionText, "Never (from " + folderName + "/)");

    SetShipRuleCommand setAlways({asset}, ShipRule::Always, nullptr);
    setAlways.Do();
    EXPECT_EQ(Describe({asset}).Caption, "Set here. Folder " + folderName + "/ says Never.");
    setAlways.Undo();
    setNever.Undo();
    EXPECT_FALSE(TryGetFolderRule(folderName, stored)) << stored;
#endif
}

// The export reads the rules of the source rooted at the asset root only. A source mounted inside the
// asset root with a higher priority holds the items under its root, so the row offers no rule for them.
TEST_F(ShipRuleRowTests, AnItemOfASourceMountedInsideTheAssetRootHasNoRow)
{
    const fs::path innerProject = s_Root / "Inner";
    const fs::path innerRoot = innerProject / "Assets";
    fs::create_directories(s_Root / "Rows");
    fs::create_directories(innerRoot / "Maps");
    AssetSourceDesc inner{};
    inner.Alias = "shiprulerowinner";
    inner.Root = innerRoot;
    inner.AuthoritativeDbFile = innerProject / "AssetDatabase.assetdb";
    inner.RegisterFileWatcher = false;
    inner.Priority = 1;
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RegisterSource(inner));
    ASSERT_TRUE(Registry().SetSourceFolderShipRule(inner.Alias, "Maps", "never"));

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    ShipRuleSelection selection;
    EXPECT_FALSE(ShipRuleSelection::TryRead(assets, s_Root, std::vector<fs::path>{innerRoot / "Maps"}, selection));
    EXPECT_FALSE(ShipRuleSelection::TryRead(assets, s_Root, std::vector<fs::path>{s_Root / "Rows", innerRoot / "Maps"},
                                            selection));
    EXPECT_TRUE(ShipRuleSelection::TryRead(assets, s_Root, std::vector<fs::path>{s_Root / "Rows"}, selection));
}

// Where roots nest, the source with the highest priority holds a folder's rule, as it holds the
// metadata of the folder's assets. A nested source of the same priority, registered later, does not.
TEST_F(ShipRuleRowTests, AFolderInANestedSourceOfNoHigherPriorityHasItsRuleInTheOuterSource)
{
    const fs::path nestedProject = s_Root / "Nested";
    const fs::path nestedRoot = nestedProject / "Assets";
    fs::create_directories(nestedRoot / "Maps");
    AssetSourceDesc nested{};
    nested.Alias = "shiprulerownested";
    nested.Root = nestedRoot;
    nested.AuthoritativeDbFile = nestedProject / "AssetDatabase.assetdb";
    nested.RegisterFileWatcher = false;
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RegisterSource(nested));

    SetShipRuleCommand set({nestedRoot / "Maps"}, ShipRule::Never, nullptr);
    set.Do();
    std::string stored;
    ASSERT_TRUE(TryGetFolderRule("Nested/Assets/Maps", stored));
    EXPECT_EQ(stored, "never");
    EXPECT_TRUE(Registry().ListSourceFolderShipRules(nested.Alias).empty());
    EXPECT_EQ(Describe({nestedRoot / "Maps"}).SelectedIndex, 2);
    set.Undo();
    EXPECT_FALSE(TryGetFolderRule("Nested/Assets/Maps", stored)) << stored;
}

namespace
{

constexpr float kLayoutTolerancePx = 0.5f;
constexpr float kAssetContentInsetPx = 16.0f;
constexpr float kDefaultRowGapPx = 4.0f;
constexpr float kExpectedLabelFraction = InspectorUI::kDefaultInspectorLabelWidthPercent * 0.01f;
constexpr float kCustomLabelWidthPercent = 50.0f;
constexpr float kCustomLabelFraction = kCustomLabelWidthPercent * 0.01f;
constexpr float kCustomRowIndentPx = 12.0f;
constexpr uint32_t kDefaultInspectorWidthPx = 360;
constexpr uint32_t kIssueReportWidthPx = 320;
constexpr uint32_t kNarrowInspectorWidthPx = 250;
constexpr int kOverrideSettleFrames = 3;
constexpr float kOverrideFrameSeconds = 1.0f / 60.0f;

struct LaidOutRowCells
{
    const UIElement* Row = nullptr;
    const UIElement* LabelCell = nullptr;
    const UIElement* Field = nullptr;
};

LaidOutRowCells ReadRowCells(const UIElement* row)
{
    LaidOutRowCells cells{};
    cells.Row = row;
    if (!row)
        return cells;
    for (const auto& child : row->GetChildren())
    {
        if (child->HasClass("inspector-label-cell"))
            cells.LabelCell = child.get();
        else if (child->HasClass("inspector-field"))
            cells.Field = child.get();
    }
    return cells;
}

float VerticalCenter(const UIElement* element)
{
    return element->GetLayoutY() + element->GetLayoutHeight() * 0.5f;
}

// Below the Inspector's step a row puts its field on its own line under the label.
bool IsStacked(const LaidOutRowCells& cells)
{
    return cells.Field->GetLayoutY() >=
           cells.LabelCell->GetLayoutY() + cells.LabelCell->GetLayoutHeight() - kLayoutTolerancePx;
}

// Checks the form of a row: the field beside a label column of the given fraction, or under a whole-width label.
void ExpectRowForm(const LaidOutRowCells& cells, bool stacked, float expectedLabelFraction, float expectedIndentPx,
                   const char* rowName, uint32_t viewportWidth)
{
    const float rowLeft = cells.Row->GetLayoutX() + expectedIndentPx;
    const float rowRight = cells.Row->GetLayoutX() + cells.Row->GetLayoutWidth();
    ASSERT_EQ(IsStacked(cells), stacked) << rowName << " has the wrong form at width " << viewportWidth;
    EXPECT_NEAR(cells.LabelCell->GetLayoutX(), rowLeft, kLayoutTolerancePx)
        << rowName << " label X does not match row indent at width " << viewportWidth;
    EXPECT_NEAR(cells.Field->GetLayoutX() + cells.Field->GetLayoutWidth(), rowRight, kLayoutTolerancePx)
        << rowName << " field does not fill the row to its right edge at width " << viewportWidth;
    if (stacked)
    {
        EXPECT_NEAR(cells.LabelCell->GetLayoutWidth(), rowRight - rowLeft, kLayoutTolerancePx)
            << rowName << " label is not whole above its field at width " << viewportWidth;
        EXPECT_NEAR(cells.Field->GetLayoutX(), rowLeft, kLayoutTolerancePx)
            << rowName << " field does not start under the label at width " << viewportWidth;
        return;
    }
    EXPECT_NEAR(cells.LabelCell->GetLayoutWidth(), (rowRight - rowLeft) * expectedLabelFraction, kLayoutTolerancePx)
        << rowName << " label cell width does not match configured label fraction at width " << viewportWidth;
    EXPECT_NEAR(VerticalCenter(cells.Field), VerticalCenter(cells.LabelCell), kLayoutTolerancePx)
        << rowName << " label and field do not share one row line at width " << viewportWidth;
}

struct ShipRuleLayoutSample
{
    InspectorLayoutTesting::InspectorLayoutFixture Fixture;
    ShipRuleRow* RuleRow = nullptr;
    const UIElement* SiblingRow = nullptr;
};

bool ApplyOverrideStylesheet(InspectorLayoutTesting::InspectorLayoutFixture& fixture, const std::string& css)
{
    auto overrideSheet = std::make_shared<Stylesheet>();
    if (!UIParsing::CSSParser::ParseStylesFromString(css, *overrideSheet))
    {
        fixture.Diagnostic = "override stylesheet did not parse";
        return false;
    }
    fixture.Ui->ReplaceGlobalStylesheetBlock({}, std::vector<StylesheetHandle>{overrideSheet});
    fixture.Ui->MarkStyleDirtyAll();
    for (int frame = 0; frame < kOverrideSettleFrames; ++frame)
        fixture.Ui->Update(kOverrideFrameSeconds, /*interactive=*/true);
    return true;
}

bool BuildShipRuleLayout(ShipRuleLayoutSample& sample, uint32_t viewportWidth, const ShipRuleSelection::State& state,
                         const std::string& overrideCss = {})
{
    auto panel = std::make_unique<UIElement>();
    panel->AddClass("inspector-panel");
    panel->Style().Set(Style::Display, DisplayMode::Flex).Set(Style::FlexDir, FlexDirection::Column);

    auto assetContent = std::make_unique<UIElement>();
    assetContent->AddClass("inspector-asset-content");
    assetContent->Style()
        .Set(Style::Display, DisplayMode::Flex)
        .Set(Style::FlexDir, FlexDirection::Column)
        .Set(Style::PaddingLeft, StyleLength::Px(kAssetContentInsetPx))
        .Set(Style::PaddingRight, StyleLength::Px(kAssetContentInsetPx));

    auto ruleRow = std::make_unique<ShipRuleRow>(state, [](std::optional<ShipRule>) {});
    sample.RuleRow = ruleRow.get();
    assetContent->AddChild(std::move(ruleRow));

    Dropdown* siblingDropdown =
        InspectorUI::AddDropdownRow(assetContent.get(), "Compression", {{"Normal", "Normal"}}, 0);
    sample.SiblingRow = InspectorUI::RowOfControl(siblingDropdown);

    panel->AddChild(std::move(assetContent));

    sample.Fixture.ViewportW = viewportWidth;
    sample.Fixture.ExtraSheets = {"Assets/UI/theme/widgets.css",
                                  GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Dropdown.css"};
    if (!sample.Fixture.Build(std::move(panel)))
        return false;
    if (!overrideCss.empty() && !ApplyOverrideStylesheet(sample.Fixture, overrideCss))
        return false;
    return true;
}

void ExpectRowAlignsWithSibling(const UIElement* row, const LaidOutRowCells& sibling, bool stacked,
                                const char* rowName, uint32_t viewportWidth,
                                float expectedLabelFraction = kExpectedLabelFraction, float expectedIndentPx = 0.0f)
{
    ASSERT_NE(row, nullptr) << rowName << " missing at width " << viewportWidth;
    const LaidOutRowCells cells = ReadRowCells(row);
    ASSERT_NE(cells.LabelCell, nullptr) << rowName << " has no label cell at width " << viewportWidth;
    ASSERT_NE(cells.Field, nullptr) << rowName << " has no field cell at width " << viewportWidth;
    ASSERT_GT(cells.Row->GetLayoutWidth(), 0.0f) << rowName << " laid out to zero width";
    ASSERT_GT(cells.Field->GetLayoutHeight(), 0.0f) << rowName << " field laid out to zero height";

    // The row takes the form of the asset rows below and follows the Inspector's indent and label width.
    ASSERT_EQ(IsStacked(sibling), stacked) << "the sibling asset row has the wrong form at width " << viewportWidth;
    ExpectRowForm(cells, stacked, expectedLabelFraction, expectedIndentPx, rowName, viewportWidth);
    EXPECT_NEAR(cells.LabelCell->GetLayoutX(), sibling.LabelCell->GetLayoutX(), kLayoutTolerancePx)
        << rowName << " label X differs from sibling asset row at width " << viewportWidth;
    EXPECT_NEAR(cells.LabelCell->GetLayoutWidth(), sibling.LabelCell->GetLayoutWidth(), kLayoutTolerancePx)
        << rowName << " label width differs from sibling asset row at width " << viewportWidth;
    EXPECT_NEAR(cells.Field->GetLayoutX(), sibling.Field->GetLayoutX(), kLayoutTolerancePx)
        << rowName << " field X differs from sibling asset row at width " << viewportWidth;
    EXPECT_NEAR(cells.Field->GetLayoutWidth(), sibling.Field->GetLayoutWidth(), kLayoutTolerancePx)
        << rowName << " field width differs from sibling asset row at width " << viewportWidth;
}

} // namespace

// Every visible row inside ShipRuleRow shares the Inspector's label and field columns with the asset rows below:
// side by side at the default widths, the field under a whole label at a narrow Inspector width.
TEST(ShipRuleRowLayout, VisibleRowsTakeTheFormOfAndAlignWithSiblingAssetRows)
{
    ShipRuleSelection::State state{};
    state.SelectedIndex = 1;
    state.Caption = "Set here. Folder Data/ says Always.";
    state.AnyOwn = true;

    constexpr std::array<uint32_t, 3> kWidths = {kDefaultInspectorWidthPx, kIssueReportWidthPx,
                                                 kNarrowInspectorWidthPx};
    for (const uint32_t viewportWidth : kWidths)
    {
        ShipRuleLayoutSample sample;
        if (!BuildShipRuleLayout(sample, viewportWidth, state))
            GTEST_SKIP() << sample.Fixture.Diagnostic;

        const LaidOutRowCells sibling = ReadRowCells(sample.SiblingRow);
        ASSERT_NE(sibling.LabelCell, nullptr);
        ASSERT_NE(sibling.Field, nullptr);

        const UIElement* body = InspectorLayoutTesting::FindByClass(sample.RuleRow, "ship-rule-body");
        ASSERT_NE(body, nullptr) << "ShipRuleRow.uxml did not load";
        ASSERT_EQ(body->GetChildren().size(), 3u);

        const bool stacked = viewportWidth == kNarrowInspectorWidthPx;
        ExpectRowAlignsWithSibling(body->GetChildren()[0].get(), sibling, stacked, "ship-rule-row", viewportWidth);
        ExpectRowAlignsWithSibling(body->GetChildren()[1].get(), sibling, stacked, "ship-rule-caption-row",
                                   viewportWidth);
        ExpectRowAlignsWithSibling(body->GetChildren()[2].get(), sibling, stacked, "ship-rule-clear-row",
                                   viewportWidth);

        // The caption and Clear rule rows continue the row above: their empty label cell adds no blank line.
        for (const size_t index : {size_t{1}, size_t{2}})
        {
            const LaidOutRowCells cells = ReadRowCells(body->GetChildren()[index].get());
            EXPECT_NEAR(cells.Field->GetLayoutY(), cells.Row->GetLayoutY(), kLayoutTolerancePx)
                << "a blank line above the field of row " << index << " at width " << viewportWidth;
        }
    }
}

// An inherited rule with a long folder caption stays inside its row and aligns with sibling asset rows
// at a narrow Inspector width.
TEST(ShipRuleRowLayout, InheritedRuleWithLongFolderTextStaysInsideItsRowAtNarrowWidth)
{
    ShipRuleSelection::State state{};
    state.SelectedIndex = -1;
    state.NoSelectionText = "Always (from Data/Environments/Subfolder/)";
    state.AnyOwn = false;

    ShipRuleLayoutSample sample;
    if (!BuildShipRuleLayout(sample, kNarrowInspectorWidthPx, state))
        GTEST_SKIP() << sample.Fixture.Diagnostic;

    const LaidOutRowCells sibling = ReadRowCells(sample.SiblingRow);
    ASSERT_NE(sibling.LabelCell, nullptr);
    ASSERT_NE(sibling.Field, nullptr);

    const UIElement* body = InspectorLayoutTesting::FindByClass(sample.RuleRow, "ship-rule-body");
    ASSERT_NE(body, nullptr) << "ShipRuleRow.uxml did not load";
    ASSERT_EQ(body->GetChildren().size(), 1u);

    ExpectRowAlignsWithSibling(body->GetChildren()[0].get(), sibling, /*stacked=*/true, "ship-rule-row",
                               kNarrowInspectorWidthPx);
}

// Non-default Inspector Label Width and Inspector Row Indent custom properties on .inspector-panel keep
// ShipRuleRow aligned with sibling asset rows in both row forms.
TEST(ShipRuleRowLayout, NonDefaultLabelWidthAndIndentAlignWithSiblingAssetRows)
{
    const std::string customRowStyleCss =
        InspectorUI::InspectorRowStylesheet(kCustomRowIndentPx, kDefaultRowGapPx, kCustomLabelWidthPercent);

    ShipRuleSelection::State state{};
    state.SelectedIndex = 1;
    state.Caption = "Set here. Folder Data/ says Always.";
    state.AnyOwn = true;

    constexpr std::array<uint32_t, 2> kWidths = {kDefaultInspectorWidthPx, kNarrowInspectorWidthPx};
    for (const uint32_t viewportWidth : kWidths)
    {
        ShipRuleLayoutSample sample;
        if (!BuildShipRuleLayout(sample, viewportWidth, state, customRowStyleCss))
            GTEST_SKIP() << sample.Fixture.Diagnostic;

        const LaidOutRowCells sibling = ReadRowCells(sample.SiblingRow);
        ASSERT_NE(sibling.LabelCell, nullptr);
        ASSERT_NE(sibling.Field, nullptr);

        const UIElement* body = InspectorLayoutTesting::FindByClass(sample.RuleRow, "ship-rule-body");
        ASSERT_NE(body, nullptr) << "ShipRuleRow.uxml did not load";
        ASSERT_EQ(body->GetChildren().size(), 3u);

        const bool stacked = viewportWidth == kNarrowInspectorWidthPx;
        ExpectRowAlignsWithSibling(body->GetChildren()[0].get(), sibling, stacked, "ship-rule-row", viewportWidth,
                                   kCustomLabelFraction, kCustomRowIndentPx);
        ExpectRowAlignsWithSibling(body->GetChildren()[1].get(), sibling, stacked, "ship-rule-caption-row",
                                   viewportWidth, kCustomLabelFraction, kCustomRowIndentPx);
        ExpectRowAlignsWithSibling(body->GetChildren()[2].get(), sibling, stacked, "ship-rule-clear-row",
                                   viewportWidth, kCustomLabelFraction, kCustomRowIndentPx);
    }
}

// A row inside an asset inspector's foldout follows non-default Inspector Label Width and Inspector Row Indent
// custom properties generated by InspectorRowStylesheet.
TEST(ShipRuleRowLayout, AssetFoldoutRowFollowsNonDefaultLabelWidthAndIndent)
{
    const std::string customRowStyleCss =
        InspectorUI::InspectorRowStylesheet(kCustomRowIndentPx, kDefaultRowGapPx, kCustomLabelWidthPercent);

    constexpr std::array<uint32_t, 2> kWidths = {kDefaultInspectorWidthPx, kNarrowInspectorWidthPx};
    for (const uint32_t viewportWidth : kWidths)
    {
        auto panel = std::make_unique<UIElement>();
        panel->AddClass("inspector-panel");
        panel->Style().Set(Style::Display, DisplayMode::Flex).Set(Style::FlexDir, FlexDirection::Column);

        auto assetContent = std::make_unique<UIElement>();
        assetContent->AddClass("inspector-asset-content");
        assetContent->Style()
            .Set(Style::Display, DisplayMode::Flex)
            .Set(Style::FlexDir, FlexDirection::Column)
            .Set(Style::PaddingLeft, StyleLength::Px(kAssetContentInsetPx))
            .Set(Style::PaddingRight, StyleLength::Px(kAssetContentInsetPx));

        auto foldoutOwned = std::make_unique<Foldout>();
        foldoutOwned->SetTitle("Nine-Slice");
        foldoutOwned->AddClass("inspector-foldout");
        Foldout* foldout = foldoutOwned.get();
        assetContent->AddChild(std::move(foldoutOwned));

        Dropdown* foldoutDropdown =
            InspectorUI::AddDropdownRow(foldout, "Filter Mode", {{"Linear", "Linear"}}, 0);
        const UIElement* foldoutRow = InspectorUI::RowOfControl(foldoutDropdown);

        panel->AddChild(std::move(assetContent));

        InspectorLayoutTesting::InspectorLayoutFixture fixture;
        fixture.ViewportW = viewportWidth;
        fixture.ExtraSheets = {"Assets/UI/theme/widgets.css",
                               GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Dropdown.css",
                               GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Foldout.css"};
        if (!fixture.Build(std::move(panel)) || !ApplyOverrideStylesheet(fixture, customRowStyleCss))
            GTEST_SKIP() << fixture.Diagnostic;

        const LaidOutRowCells cells = ReadRowCells(foldoutRow);
        ASSERT_NE(cells.Row, nullptr) << "asset foldout row missing at width " << viewportWidth;
        ASSERT_NE(cells.LabelCell, nullptr) << "asset foldout row has no label cell at width " << viewportWidth;
        ASSERT_NE(cells.Field, nullptr) << "asset foldout row has no field cell at width " << viewportWidth;
        ASSERT_GT(cells.Row->GetLayoutWidth(), 0.0f);
        ASSERT_GT(cells.Field->GetLayoutWidth(), 0.0f);
        ASSERT_GT(cells.Field->GetLayoutHeight(), 0.0f);

        ExpectRowForm(cells, viewportWidth == kNarrowInspectorWidthPx, kCustomLabelFraction, kCustomRowIndentPx,
                      "asset foldout row", viewportWidth);
    }
}
