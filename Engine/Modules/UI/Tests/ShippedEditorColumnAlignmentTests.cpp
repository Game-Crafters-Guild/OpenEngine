// Editor list rows, tree rows, and field labels keep RTL-starting names anchored
// at the column start (explicit text-align: left) while preserving RTL glyph order
// inside the name. Centered thumbnail/list columns, right-aligned numeric columns,
// free-text TextAreas, and unstyled game UI labels keep their own alignment rules.

#include "RobotoTestFont.h"
#include "UIRgTestHarness.h"

#include "../Source/TextShapeCache.h"

#include "Core/ApplicationPaths.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextArea.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

std::string ReadShippedSheet(const char* relative)
{
    std::ifstream in(ApplicationPaths::GetExecutableDirectory() / "Assets" / "UI" / relative, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

void AttachShippedSheet(UIManager& ui, const char* relative)
{
    const std::string css = ReadShippedSheet(relative);
    ASSERT_FALSE(css.empty()) << "shipped stylesheet missing: " << relative;
    Stylesheet sheet{};
    ASSERT_TRUE(UIParsing::CSSParser::ParseStylesFromString(css, sheet))
        << "shipped stylesheet failed to parse: " << relative;
    ui.AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
}

void AttachInlineSheet(UIManager& ui, const char* css)
{
    Stylesheet sheet{};
    ASSERT_TRUE(UIParsing::CSSParser::ParseStylesFromString(css, sheet));
    ui.AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
}

std::vector<UI::UIPrimitive> SlugGlyphPrims(UIManager& ui, const UIElement& el)
{
    std::vector<UI::UIPrimitive> out;
    for (uint16_t i = 0;; ++i)
    {
        const UI::UIPrimitive* p = ui.PeekPrimitiveForTesting(el, i);
        if (!p)
            break;
        if (UI::GetMode(p->ModeAndFlags) == UI::PrimitiveMode::Slug)
            out.push_back(*p);
    }
    return out;
}

float ContentLeft(const UIElement& el)
{
    const ResolvedStyle& rs = el.GetResolvedStyle();
    return el.GetLayoutX() + rs.Layout.Padding.Left + rs.Layout.BorderWidth.Left;
}

float ContentRight(const UIElement& el)
{
    const ResolvedStyle& rs = el.GetResolvedStyle();
    return el.GetLayoutX() + el.GetLayoutWidth() - rs.Layout.Padding.Right - rs.Layout.BorderWidth.Right;
}

} // namespace

TEST(ShippedEditorColumnAlignmentTests, EditorListTreeAndFieldLabelsKeepRtlNamesAtColumnStart)
{
    // Arabic alef (U+0627, narrow) + space + beh (U+0628, wide): in visual RTL order,
    // wide beh draws left of narrow alef so glyph ordering is directly observable.
    constexpr const char* kRtlArabicPair = "\xD8\xA7 \xD8\xA8";
    // Hebrew asset name starting with an RTL letter.
    constexpr const char* kRtlHebrewName = "\xD7\x90\xD7\x91\xD7\x92\xD7\x93.scene";

    SharedDeviceReleaseRetirement releaseRetirement;
    Rendering::IDevice* dev = SharedHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";

    UIRegistration::RegisterBuiltInControls();

    const std::vector<uint8_t> arabicFont = UITesting::LoadStagedFontBytes("NotoSansArabic-Regular.ttf");
    if (arabicFont.empty())
        GTEST_SKIP() << "NotoSansArabic-Regular.ttf not staged";

    auto ui = std::make_unique<UIManager>(dev);
    ASSERT_TRUE(ui->SetDefaultFontBytes(arabicFont));

    // Attach shipped Editor sheets in theme.css cascade order, plus control/panel sheets.
    const char* kEditorSheets[] = {
        "theme/tokens.css",
        "theme/core.css",
        "controls/table-view.css",
        "theme/views.css",
        "theme/inspector.css",
        "controls/AssetField.css",
        "panels/SettingsPanel.css",
        "panels/VramPanel.css",
    };
    for (const char* sheet : kEditorSheets)
        AttachShippedSheet(*ui, sheet);

    // Give each container explicit deterministic geometry so every label has generous slack
    // (> 200px) where left vs right alignment separates glyphs cleanly.
    AttachInlineSheet(*ui, R"(
        #test-root { display: flex; flex-direction: column; width: 420px; height: 600px; }
        .test-cell { width: 320px; height: 28px; }
        .tree { width: 320px; height: 32px; flex-grow: 0; }
        .tree .tree-item { width: 320px; height: 28px; }
        .tree .tree-item .tree-title { padding-left: 0px; width: 300px; height: 24px; }
        .list-item { width: 320px; height: 28px; padding: 0px; }
        .list-item .list-label { flex-basis: 300px; max-width: 300px; width: 300px; height: 24px; }
        .list-item .list-dimensions { flex-basis: 120px; max-width: 120px; width: 120px; height: 24px; }
        .table-view-row { width: 320px; height: 28px; }
        .table-view-cell { width: 300px; height: 24px; padding: 0px; }
        .inspector-row { width: 320px; height: 28px; flex-wrap: nowrap; }
        .inspector-label-cell { width: 220px; min-width: 220px; max-width: 220px; height: 24px; }
        .inspector-label { width: 220px; height: 24px; }
        .inspector-header-container { width: 320px; height: 36px; padding: 0px; }
        .inspector-header { width: 300px; height: 24px; margin-left: 0px; }
        .settings-row { width: 420px; height: 28px; }
        .settings-row-label { width: 220px; flex-basis: 220px; max-width: 220px; height: 24px; }
        .asset-field { width: 300px; height: 28px; padding: 0px; }
        .asset-field-name { width: 280px; height: 24px; }
        .grid-cell { width: 120px; height: 40px; }
        .grid-title { width: 120px; height: 24px; padding: 0px; }
        #free-text { width: 300px; height: 40px; }
    )");

    auto root = std::make_unique<UIElement>();
    root->SetId("test-root");

    // 1. Tree row title (Hierarchy / Assets folder tree)
    Label* treeTitle = nullptr;
    Label* treeTitleHebrew = nullptr;
    {
        auto tree = std::make_unique<UIElement>();
        tree->AddClass("tree");
        auto row = std::make_unique<UIElement>();
        row->AddClass("tree-item");
        auto title = std::make_unique<Label>();
        title->AddClass("tree-title");
        title->SetText(kRtlArabicPair);
        treeTitle = title.get();
        row->AddChild(std::move(title));
        tree->AddChild(std::move(row));
        root->AddChild(std::move(tree));
    }
    {
        auto tree = std::make_unique<UIElement>();
        tree->AddClass("tree");
        auto row = std::make_unique<UIElement>();
        row->AddClass("tree-item");
        auto title = std::make_unique<Label>();
        title->AddClass("tree-title");
        title->SetText(kRtlHebrewName);
        treeTitleHebrew = title.get();
        row->AddChild(std::move(title));
        tree->AddChild(std::move(row));
        root->AddChild(std::move(tree));
    }

    // 2. List row label (Assets list Name column) + centered Dimensions column
    Label* listLabel = nullptr;
    Label* listDimensions = nullptr;
    {
        auto row = std::make_unique<UIElement>();
        row->AddClass("list-item");
        auto name = std::make_unique<Label>();
        name->AddClass("list-label");
        name->SetText(kRtlArabicPair);
        listLabel = name.get();
        auto dims = std::make_unique<Label>();
        dims->AddClass("list-dimensions");
        dims->SetText("1024x1024");
        listDimensions = dims.get();
        row->AddChild(std::move(name));
        row->AddChild(std::move(dims));
        root->AddChild(std::move(row));
    }

    // 3. TableView name cell + right-aligned numeric details cell (VRAM panel)
    Label* tableNameCell = nullptr;
    Label* tableNumericCell = nullptr;
    {
        auto row = std::make_unique<UIElement>();
        row->AddClass("table-view-row");
        auto nameCell = std::make_unique<UIElement>();
        nameCell->AddClass("table-view-cell");
        auto name = std::make_unique<Label>();
        name->AddClass("vram-cell-name");
        name->SetText(kRtlArabicPair);
        tableNameCell = name.get();
        nameCell->AddChild(std::move(name));

        auto detailsCell = std::make_unique<UIElement>();
        detailsCell->AddClass("table-view-cell");
        auto details = std::make_unique<Label>();
        details->AddClass("vram-cell-details");
        details->SetText("12.4 MB");
        tableNumericCell = details.get();
        detailsCell->AddChild(std::move(details));

        row->AddChild(std::move(nameCell));
        row->AddChild(std::move(detailsCell));
        root->AddChild(std::move(row));
    }

    // 4. Inspector field label + Inspector entity/asset header
    Label* inspectorLabel = nullptr;
    {
        auto row = std::make_unique<UIElement>();
        row->AddClass("inspector-row");
        auto cell = std::make_unique<UIElement>();
        cell->AddClass("inspector-label-cell");
        auto lbl = std::make_unique<Label>();
        lbl->AddClass("inspector-label");
        lbl->SetText(kRtlArabicPair);
        inspectorLabel = lbl.get();
        cell->AddChild(std::move(lbl));
        row->AddChild(std::move(cell));
        root->AddChild(std::move(row));
    }
    Label* inspectorHeader = nullptr;
    {
        auto headerBox = std::make_unique<UIElement>();
        headerBox->AddClass("inspector-header-container");
        auto hdr = std::make_unique<Label>();
        hdr->AddClass("inspector-header");
        hdr->SetText(kRtlArabicPair);
        inspectorHeader = hdr.get();
        headerBox->AddChild(std::move(hdr));
        root->AddChild(std::move(headerBox));
    }

    // 5. Settings row label + AssetField name
    Label* settingsLabel = nullptr;
    {
        auto row = std::make_unique<UIElement>();
        row->AddClass("settings-row");
        auto lbl = std::make_unique<Label>();
        lbl->AddClass("settings-row-label");
        lbl->SetText(kRtlArabicPair);
        settingsLabel = lbl.get();
        row->AddChild(std::move(lbl));
        root->AddChild(std::move(row));
    }
    Label* assetFieldName = nullptr;
    {
        auto field = std::make_unique<UIElement>();
        field->AddClass("asset-field");
        auto lbl = std::make_unique<Label>();
        lbl->AddClass("asset-field-name");
        lbl->SetText(kRtlArabicPair);
        assetFieldName = lbl.get();
        field->AddChild(std::move(lbl));
        root->AddChild(std::move(field));
    }

    // 6. Grid thumbnail title (must stay centered)
    Label* gridTitle = nullptr;
    {
        auto cell = std::make_unique<UIElement>();
        cell->AddClass("grid-cell");
        auto title = std::make_unique<Label>();
        title->AddClass("grid-title");
        title->SetText(kRtlArabicPair);
        gridTitle = title.get();
        cell->AddChild(std::move(title));
        root->AddChild(std::move(cell));
    }

    // 7. Free-text TextArea under Editor theme (must NOT be forced text-align: left)
    TextArea* freeTextArea = nullptr;
    {
        auto ta = std::make_unique<TextArea>();
        ta->SetId("free-text");
        ta->SetValue(kRtlArabicPair);
        freeTextArea = ta.get();
        root->AddChild(std::move(ta));
    }

    ui->SetRoot(std::move(root));
    UiRgHarness rg(dev);
    for (int i = 0; i < 4; ++i)
    {
        ui->Update(0.016f, /*interactive=*/true);
        DriveUiRender(*ui, rg);
    }

    // Check Hebrew tree row contract (independent of font Hebrew glyph coverage).
    {
        const auto& vs = treeTitleHebrew->GetResolvedStyle().Visual;
        EXPECT_TRUE(vs.TextAlignSpecified) << "tree-title must declare explicit text-align";
        EXPECT_EQ(vs.TextAlign, TextAlign::Left);
        EXPECT_EQ(EffectiveTextAlign(vs, /*isRightToLeft=*/true), TextAlign::Left);
    }

    struct ColumnStartCase
    {
        const char* Name;
        Label* Element;
    };
    const ColumnStartCase kColumnStartCases[] = {
        {"tree-title", treeTitle},
        {"list-label", listLabel},
        {"table-view-cell (.vram-cell-name)", tableNameCell},
        {"inspector-label", inspectorLabel},
        {"inspector-header", inspectorHeader},
        {"settings-row-label", settingsLabel},
        {"asset-field-name", assetFieldName},
    };

    for (const ColumnStartCase& c : kColumnStartCases)
    {
        SCOPED_TRACE(c.Name);
        const auto& vs = c.Element->GetResolvedStyle().Visual;
        EXPECT_TRUE(vs.TextAlignSpecified) << c.Name << " must declare explicit text-align: left";
        EXPECT_EQ(vs.TextAlign, TextAlign::Left);
        EXPECT_EQ(EffectiveTextAlign(vs, /*isRightToLeft=*/true), TextAlign::Left);

        const auto glyphs = SlugGlyphPrims(*ui, *c.Element);
        ASSERT_EQ(glyphs.size(), 2u) << c.Name << " should render 2 Arabic glyphs (beh, alef)";
        const float left = ContentLeft(*c.Element);
        const float right = ContentRight(*c.Element);
        ASSERT_GT(right - left, 150.0f) << c.Name << " box must be wide enough to distinguish alignment";

        // Anchored at column start (left edge), NOT right edge.
        const float minX = std::min(glyphs[0].X, glyphs[1].X);
        const float maxRight = std::max(glyphs[0].X + glyphs[0].W, glyphs[1].X + glyphs[1].W);
        EXPECT_NEAR(minX, left, 6.0f) << c.Name << " must stay at column start (left edge)";
        EXPECT_LT(maxRight, left + (right - left) * 0.5f) << c.Name << " must not jump to the right edge";

        // Letters inside the name still follow RTL order: wide beh left of narrow alef.
        EXPECT_LT(glyphs[0].X, glyphs[1].X);
        EXPECT_GT(glyphs[0].W, glyphs[1].W + 3.0f)
            << c.Name << " must keep RTL glyph order (wide beh left of narrow alef)";
    }

    // Centered and right-aligned columns keep their explicit alignment.
    EXPECT_TRUE(gridTitle->GetResolvedStyle().Visual.TextAlignSpecified);
    EXPECT_EQ(gridTitle->GetResolvedStyle().Visual.TextAlign, TextAlign::Center);
    EXPECT_TRUE(listDimensions->GetResolvedStyle().Visual.TextAlignSpecified);
    EXPECT_EQ(listDimensions->GetResolvedStyle().Visual.TextAlign, TextAlign::Center);
    EXPECT_TRUE(tableNumericCell->GetResolvedStyle().Visual.TextAlignSpecified);
    EXPECT_EQ(tableNumericCell->GetResolvedStyle().Visual.TextAlign, TextAlign::Right);

    // Free-text TextArea stays auto-aligned by paragraph direction.
    EXPECT_FALSE(freeTextArea->GetResolvedStyle().Visual.TextAlignSpecified);
    EXPECT_EQ(EffectiveTextAlign(freeTextArea->GetResolvedStyle().Visual, /*isRightToLeft=*/true),
              TextAlign::Right);
}

TEST(ShippedEditorColumnAlignmentTests, UnstyledGameUiLabelKeepsRtlParagraphAutoAlignment)
{
    constexpr const char* kRtlArabicPair = "\xD8\xA7 \xD8\xA8";

    SharedDeviceReleaseRetirement releaseRetirement;
    Rendering::IDevice* dev = SharedHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";

    UIRegistration::RegisterBuiltInControls();

    const std::vector<uint8_t> arabicFont = UITesting::LoadStagedFontBytes("NotoSansArabic-Regular.ttf");
    if (arabicFont.empty())
        GTEST_SKIP() << "NotoSansArabic-Regular.ttf not staged";

    auto ui = std::make_unique<UIManager>(dev);
    ASSERT_TRUE(ui->SetDefaultFontBytes(arabicFont));
    AttachInlineSheet(*ui, "#test-root { width: 320px; height: 60px; } #game-label { width: 300px; height: 28px; }");

    auto root = std::make_unique<UIElement>();
    root->SetId("test-root");
    auto label = std::make_unique<Label>();
    label->SetId("game-label");
    label->SetText(kRtlArabicPair);
    Label* lbl = label.get();
    root->AddChild(std::move(label));
    ui->SetRoot(std::move(root));

    UiRgHarness rg(dev);
    for (int i = 0; i < 4; ++i)
    {
        ui->Update(0.016f, /*interactive=*/true);
        DriveUiRender(*ui, rg);
    }

    const auto& vs = lbl->GetResolvedStyle().Visual;
    EXPECT_FALSE(vs.TextAlignSpecified);
    EXPECT_EQ(EffectiveTextAlign(vs, /*isRightToLeft=*/true), TextAlign::Right);

    const auto glyphs = SlugGlyphPrims(*ui, *lbl);
    ASSERT_EQ(glyphs.size(), 2u);
    const float maxRight = std::max(glyphs[0].X + glyphs[0].W, glyphs[1].X + glyphs[1].W);
    const float minX = std::min(glyphs[0].X, glyphs[1].X);
    EXPECT_NEAR(maxRight, ContentRight(*lbl), 6.0f) << "unstyled game UI RTL label must auto-align right";
    EXPECT_GT(minX, ContentLeft(*lbl) + 150.0f);
    EXPECT_LT(glyphs[0].X, glyphs[1].X);
    EXPECT_GT(glyphs[0].W, glyphs[1].W + 3.0f);
}
