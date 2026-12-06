// The Scene View toolbar laid out from SceneViewPanel.uxml over the real editor stylesheets:
// controls never overlap horizontally or vertically across narrow widths, stay within the toolbar
// bounds, and keep their single-row order at wide pane widths.

#include "InspectorLayoutFixture.h"
#include "Mathematics/Rect.h"
#include "Types/StringId.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/MaskField.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/UIElement.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace
{

using GameEngine::Button;
using GameEngine::MaskField;
using GameEngine::MaskOption;
using GameEngine::UIElement;
using GameEngine::operator""_sid;
using GameEngine::Mathematics::Rect;

constexpr uint32_t kPaneHeight = 600u;
constexpr uint32_t kWidePaneWidth = 1000u;
constexpr uint32_t kReportedNarrowWidth = 300u;
constexpr uint32_t kReportedThresholdWidth = 321u;
constexpr std::array<uint32_t, 10> kSweepPaneWidths = {
    220u, 260u, 300u, 321u, 360u, 410u, 480u, 560u, 600u, 1000u};
constexpr float kSingleRowToolbarHeightPx = 36.0f;
constexpr float kTolerancePx = 0.5f;
constexpr int kSettleFrames = 3;
constexpr float kFrameSeconds = 1.0f / 60.0f;
constexpr const char* kNoDevice = "no Vulkan device";
constexpr size_t kMaxBookmarks = 9u;

struct NamedControl
{
    std::string Name;
    const UIElement* Element = nullptr;
};

Rect BoxOf(const UIElement& element)
{
    return Rect{element.GetLayoutX(), element.GetLayoutY(), element.GetLayoutWidth(),
                element.GetLayoutHeight()};
}

std::string FormatRect(const Rect& box)
{
    std::ostringstream out;
    out << "[" << box.X << ", " << box.Y << " -> " << box.Right() << ", " << box.Bottom() << " ("
        << box.Width << "x" << box.Height << ")]";
    return out.str();
}

// Mirrors the DOM built by CameraBookmarksWidget::CameraBookmarksWidget() (host + row) and
// CameraBookmarksWidget::RebuildButtons() (default slot, numbered slots, and trailing "+")
// in Apps/Editor/Source/UI/Controls/Widgets/CameraBookmarksWidget.cpp.
void PopulateCameraBookmarks(UIElement& bookmarksHost, size_t bookmarkCount)
{
    bookmarksHost.AddClass("camera-bookmarks");
    auto row = std::make_unique<UIElement>();
    row->AddClass("camera-bookmarks-row");

    auto defaultSlot = std::make_unique<Button>();
    defaultSlot->SetId("CameraBookmark_Default");
    defaultSlot->AddClass("camera-bookmarks-slot");
    defaultSlot->AddClass("cambookmark-icon");
    row->AddChild(std::move(defaultSlot));

    for (size_t slotIndex = 0; slotIndex < bookmarkCount; ++slotIndex)
    {
        auto slotButton = std::make_unique<Button>();
        slotButton->SetId("CameraBookmark_" + std::to_string(slotIndex + 1u));
        slotButton->AddClass("camera-bookmarks-slot");
        slotButton->SetText(std::to_string(slotIndex + 1u));
        row->AddChild(std::move(slotButton));
    }

    if (bookmarkCount < kMaxBookmarks)
    {
        auto addButton = std::make_unique<Button>();
        addButton->AddClass("icon-button");
        addButton->AddClass("plus-icon");
        row->AddChild(std::move(addButton));
    }

    bookmarksHost.AddChild(std::move(row));
}

// Replaces the placeholder parsed from <SceneViewLayersField> with a real MaskField carrying the
// same id, class, and layer summary ("Everything" by default).
MaskField* ReplaceLayersFilterPlaceholder(UIElement& toolbar, uint32_t layerBits)
{
    UIElement* placeholder = toolbar.FindById("SceneViewLayersFilter"_sid);
    if (!placeholder)
        return nullptr;
    UIElement* parent = placeholder->GetParent();
    if (!parent)
        return nullptr;

    size_t insertIndex = 0u;
    const auto& siblings = parent->GetChildren();
    for (size_t childIndex = 0; childIndex < siblings.size(); ++childIndex)
    {
        if (siblings[childIndex].get() == placeholder)
        {
            insertIndex = childIndex;
            break;
        }
    }

    auto taken = parent->TakeChild(placeholder);
    (void)taken;

    auto field = std::make_unique<MaskField>();
    field->SetId("SceneViewLayersFilter");
    field->AddClass("sceneview-layers-field");
    const std::array<MaskOption, 4> options = {{
        {1u << 0u, "Default"},
        {1u << 1u, "TransparentFX"},
        {1u << 2u, "UI"},
        {1u << 3u, "Foliage"},
    }};
    field->SetOptions(options);
    field->SetSummaryNoun("layers");
    field->SetValueWithoutNotify(layerBits);

    MaskField* rawField = field.get();
    parent->InsertChild(insertIndex, std::move(field));
    return rawField;
}

bool IsVisibleInLayout(const UIElement& element)
{
    return !element.HasClass("hidden");
}

// Collects every visible interactive control inside the toolbar: bookmark buttons, the add button,
// inline tool buttons, the layer filter field, and every right-side toolbar button.
void CollectVisibleToolbarControls(const UIElement& node, std::vector<NamedControl>& outControls)
{
    if (!IsVisibleInLayout(node))
        return;

    const bool isLeafControl =
        dynamic_cast<const Button*>(&node) != nullptr ||
        dynamic_cast<const MaskField*>(&node) != nullptr;
    if (isLeafControl)
    {
        std::string label = node.GetId();
        if (label.empty())
            label = node.HasClass("plus-icon") ? "CameraBookmarks_Add(+)" : "<unnamed>";
        outControls.push_back(NamedControl{std::move(label), &node});
        return;
    }

    for (const auto& child : node.GetChildren())
    {
        if (child)
            CollectVisibleToolbarControls(*child, outControls);
    }
}

struct ToolbarSceneOptions
{
    size_t BookmarkCount = 0u;
    bool ShowInlineToolButtons = false;
    bool HideCameraBookmarks = false;
    uint32_t LayerBits = 0x0Fu; // all four options set -> "Everything"
};

struct ToolbarScene
{
    InspectorLayoutTesting::InspectorLayoutFixture Fixture;
    UIElement* Toolbar = nullptr;
    UIElement* CameraBookmarks = nullptr;
    UIElement* AddBookmarkButton = nullptr;
    MaskField* LayersFilter = nullptr;

    bool Build(uint32_t paneWidth, const ToolbarSceneOptions& options = {})
    {
        Fixture.ViewportW = paneWidth;
        Fixture.ViewportH = kPaneHeight;
        // Sheet order mirrors SceneViewPanel: editor theme sheets first, control sheets at Control
        // origin, theme/scene-view.css, then SceneViewPanel.css last.
        Fixture.ExtraSheets = {
            "Assets/UI/theme/widgets.css",
            "Assets/UI/theme/scene-view.css",
            GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Button.css",
            GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Dropdown.css",
            GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/MaskField.css",
            "Assets/UI/panels/SceneViewPanel.css",
        };

        const std::string layoutXml =
            InspectorLayoutTesting::ReadEditorFile("Assets/UI/panels/SceneViewPanel.uxml");
        if (layoutXml.empty())
        {
            Fixture.Diagnostic = "SceneViewPanel.uxml did not read";
            return false;
        }

        std::unique_ptr<UIElement> panelRoot;
        if (!GameEngine::UIParsing::XMLParser::ParseLayoutFromString(layoutXml, panelRoot) ||
            !panelRoot)
        {
            Fixture.Diagnostic = "SceneViewPanel.uxml did not parse";
            return false;
        }

        Toolbar = panelRoot->FindById("SceneViewToolbar"_sid);
        if (!Toolbar)
        {
            Fixture.Diagnostic = "SceneViewToolbar id missing from SceneViewPanel.uxml";
            return false;
        }

        CameraBookmarks = Toolbar->FindById("CameraBookmarks"_sid);
        if (!CameraBookmarks)
        {
            Fixture.Diagnostic = "CameraBookmarks id missing from SceneViewPanel.uxml";
            return false;
        }
        PopulateCameraBookmarks(*CameraBookmarks, options.BookmarkCount);
        AddBookmarkButton = InspectorLayoutTesting::FindByClass(CameraBookmarks, "plus-icon");
        if (options.HideCameraBookmarks)
            CameraBookmarks->AddClass("hidden");

        if (options.ShowInlineToolButtons)
        {
            if (UIElement* inlineTools = Toolbar->FindById("InlineToolButtons"_sid))
                inlineTools->RemoveClass("hidden");
        }

        LayersFilter = ReplaceLayersFilterPlaceholder(*Toolbar, options.LayerBits);
        if (!LayersFilter)
        {
            Fixture.Diagnostic = "SceneViewLayersFilter id missing from SceneViewPanel.uxml";
            return false;
        }

        return Fixture.Build(std::move(panelRoot));
    }

    void ResizeTo(uint32_t paneWidth)
    {
        Fixture.Ui->SetLayoutSizeOverride(paneWidth, kPaneHeight);
        for (int frame = 0; frame < kSettleFrames; ++frame)
            Fixture.Ui->Update(kFrameSeconds, /*interactive=*/true);
    }
};

void ExpectNoToolbarOverlapOrOverflow(const UIElement& toolbar, uint32_t paneWidth,
                                      const char* scenario)
{
    const Rect toolbarBox = BoxOf(toolbar);
    ASSERT_GT(toolbarBox.Width, 0.0f) << scenario << " @ " << paneWidth << "px";
    ASSERT_GT(toolbarBox.Height, 0.0f) << scenario << " @ " << paneWidth << "px";
    EXPECT_LE(toolbarBox.Width, static_cast<float>(paneWidth) + kTolerancePx)
        << scenario << " @ " << paneWidth << "px: toolbar exceeded pane width";

    std::vector<NamedControl> controls;
    CollectVisibleToolbarControls(toolbar, controls);
    ASSERT_FALSE(controls.empty()) << scenario << " @ " << paneWidth << "px";

    for (const NamedControl& control : controls)
    {
        const Rect box = BoxOf(*control.Element);
        EXPECT_GT(box.Width, 0.0f)
            << scenario << " @ " << paneWidth << "px: " << control.Name << " collapsed in width";
        EXPECT_GT(box.Height, 0.0f)
            << scenario << " @ " << paneWidth << "px: " << control.Name << " collapsed in height";
        EXPECT_GE(box.X, toolbarBox.X - kTolerancePx)
            << scenario << " @ " << paneWidth << "px: " << control.Name << " " << FormatRect(box)
            << " clipped left of toolbar " << FormatRect(toolbarBox);
        EXPECT_LE(box.Right(), toolbarBox.Right() + kTolerancePx)
            << scenario << " @ " << paneWidth << "px: " << control.Name << " " << FormatRect(box)
            << " overflowed right of toolbar " << FormatRect(toolbarBox);
        EXPECT_GE(box.Y, toolbarBox.Y - kTolerancePx)
            << scenario << " @ " << paneWidth << "px: " << control.Name << " " << FormatRect(box)
            << " clipped above toolbar " << FormatRect(toolbarBox);
        EXPECT_LE(box.Bottom(), toolbarBox.Bottom() + kTolerancePx)
            << scenario << " @ " << paneWidth << "px: " << control.Name << " " << FormatRect(box)
            << " overflowed below toolbar " << FormatRect(toolbarBox);
    }

    for (size_t firstIndex = 0; firstIndex < controls.size(); ++firstIndex)
    {
        const Rect firstBox = BoxOf(*controls[firstIndex].Element);
        for (size_t secondIndex = firstIndex + 1u; secondIndex < controls.size(); ++secondIndex)
        {
            const Rect secondBox = BoxOf(*controls[secondIndex].Element);
            const Rect overlap = firstBox.Intersection(secondBox);
            const bool overlapsBeyondTolerance =
                overlap.Width > kTolerancePx && overlap.Height > kTolerancePx;
            EXPECT_FALSE(overlapsBeyondTolerance)
                << scenario << " @ " << paneWidth << "px: " << controls[firstIndex].Name << " "
                << FormatRect(firstBox) << " overlaps " << controls[secondIndex].Name << " "
                << FormatRect(secondBox) << " by " << overlap.Width << "x" << overlap.Height;
        }
    }
}

} // namespace

TEST(SceneViewToolbarLayoutTests, NarrowPaneDoesNotOverlapAddButtonAndLayersFilter)
{
    ToolbarScene scene;
    if (!scene.Build(kReportedNarrowWidth))
    {
        if (scene.Fixture.Diagnostic == kNoDevice)
            GTEST_SKIP() << kNoDevice;
        FAIL() << scene.Fixture.Diagnostic;
    }

    ASSERT_NE(scene.AddBookmarkButton, nullptr);
    ASSERT_NE(scene.LayersFilter, nullptr);

    for (const uint32_t paneWidth : {kReportedNarrowWidth, kReportedThresholdWidth})
    {
        scene.ResizeTo(paneWidth);
        const Rect addBox = BoxOf(*scene.AddBookmarkButton);
        const Rect filterBox = BoxOf(*scene.LayersFilter);
        const bool sameRow =
            addBox.Y < filterBox.Bottom() - kTolerancePx &&
            filterBox.Y < addBox.Bottom() - kTolerancePx;
        if (sameRow)
        {
            EXPECT_GE(filterBox.X, addBox.Right() - kTolerancePx)
                << paneWidth << "px: SceneViewLayersFilter " << FormatRect(filterBox)
                << " overlaps CameraBookmarks '+' " << FormatRect(addBox);
        }
        ExpectNoToolbarOverlapOrOverflow(*scene.Toolbar, paneWidth, "narrow default");
    }

    for (const uint32_t paneWidth : kSweepPaneWidths)
    {
        scene.ResizeTo(paneWidth);
        ExpectNoToolbarOverlapOrOverflow(*scene.Toolbar, paneWidth, "width sweep");
    }
}

TEST(SceneViewToolbarLayoutTests, WidePaneKeepsSingleRowAndLeftToRightOrder)
{
    ToolbarScene scene;
    if (!scene.Build(kWidePaneWidth))
    {
        if (scene.Fixture.Diagnostic == kNoDevice)
            GTEST_SKIP() << kNoDevice;
        FAIL() << scene.Fixture.Diagnostic;
    }

    ExpectNoToolbarOverlapOrOverflow(*scene.Toolbar, kWidePaneWidth, "wide default");
    EXPECT_NEAR(scene.Toolbar->GetLayoutHeight(), kSingleRowToolbarHeightPx, kTolerancePx);

    std::vector<NamedControl> controls;
    CollectVisibleToolbarControls(*scene.Toolbar, controls);
    ASSERT_GE(controls.size(), 16u);

    const float firstCenterY =
        controls.front().Element->GetLayoutY() + controls.front().Element->GetLayoutHeight() * 0.5f;
    for (size_t controlIndex = 0; controlIndex < controls.size(); ++controlIndex)
    {
        const Rect currentBox = BoxOf(*controls[controlIndex].Element);
        const float centerY = currentBox.Y + currentBox.Height * 0.5f;
        EXPECT_NEAR(centerY, firstCenterY, 2.0f)
            << controls[controlIndex].Name << " left the single toolbar row at wide width";
        if (controlIndex > 0u)
        {
            const Rect previousBox = BoxOf(*controls[controlIndex - 1u].Element);
            EXPECT_GE(currentBox.X, previousBox.Right() - kTolerancePx)
                << controls[controlIndex].Name << " is not strictly right of "
                << controls[controlIndex - 1u].Name;
        }
    }
}

TEST(SceneViewToolbarLayoutTests, MultipleBookmarksDoNotOverlapAtNarrowWidths)
{
    for (const size_t bookmarkCount : {size_t{4u}, kMaxBookmarks})
    {
        ToolbarSceneOptions options;
        options.BookmarkCount = bookmarkCount;
        // Clear one layer so the filter renders a longer "All but <name>" label.
        options.LayerBits = 0x0Du;

        ToolbarScene scene;
        if (!scene.Build(kReportedNarrowWidth, options))
        {
            if (scene.Fixture.Diagnostic == kNoDevice)
                GTEST_SKIP() << kNoDevice;
            FAIL() << scene.Fixture.Diagnostic;
        }

        const std::string scenario = "bookmarks=" + std::to_string(bookmarkCount);
        for (const uint32_t paneWidth : {240u, kReportedNarrowWidth, kReportedThresholdWidth, kWidePaneWidth})
        {
            scene.ResizeTo(paneWidth);
            ExpectNoToolbarOverlapOrOverflow(*scene.Toolbar, paneWidth, scenario.c_str());
        }
    }
}

TEST(SceneViewToolbarLayoutTests, InlineToolButtonsDoNotOverlapAtNarrowWidths)
{
    ToolbarSceneOptions options;
    options.ShowInlineToolButtons = true;

    ToolbarScene scene;
    if (!scene.Build(kReportedNarrowWidth, options))
    {
        if (scene.Fixture.Diagnostic == kNoDevice)
            GTEST_SKIP() << kNoDevice;
        FAIL() << scene.Fixture.Diagnostic;
    }

    for (const uint32_t paneWidth : {240u, kReportedNarrowWidth, kReportedThresholdWidth, kWidePaneWidth})
    {
        scene.ResizeTo(paneWidth);
        ExpectNoToolbarOverlapOrOverflow(*scene.Toolbar, paneWidth, "inline tools visible");
    }
}

TEST(SceneViewToolbarLayoutTests, HiddenCameraBookmarksKeepsControlsInsideToolbar)
{
    ToolbarSceneOptions options;
    options.HideCameraBookmarks = true;

    ToolbarScene scene;
    if (!scene.Build(kReportedNarrowWidth, options))
    {
        if (scene.Fixture.Diagnostic == kNoDevice)
            GTEST_SKIP() << kNoDevice;
        FAIL() << scene.Fixture.Diagnostic;
    }

    for (const uint32_t paneWidth : {240u, kReportedNarrowWidth, kReportedThresholdWidth, kWidePaneWidth})
    {
        scene.ResizeTo(paneWidth);
        ExpectNoToolbarOverlapOrOverflow(*scene.Toolbar, paneWidth, "bookmarks hidden");
    }
    EXPECT_NEAR(scene.Toolbar->GetLayoutHeight(), kSingleRowToolbarHeightPx, kTolerancePx);
}
