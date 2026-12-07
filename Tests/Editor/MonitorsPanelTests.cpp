// Monitors panel row and chart-header layout over shipped stylesheets: values size to their own
// unwrapped text right-aligned, names take remaining width and ellipsize, tooltips open only when cut.
// Group collapse, chart order and chart rows through clicks, drags, undo and redo.

#include "Panels/MonitorsPanel.h"

#include "Core/DebugMetrics.h"
#include "Core/Engine.h"
#include "InspectorLayoutFixture.h"
#include "UI/Controls/Checkbox.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ScrollView.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"
#include "UIRgTestHarness.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{

using GameEngine::Checkbox;
using GameEngine::DisplayMode;
using GameEngine::Label;
using GameEngine::MonitorsPanel;
using GameEngine::Overflow;
using GameEngine::ResolvedStyle;
using GameEngine::ScrollView;
using GameEngine::TextAlign;
using GameEngine::TextOverflowMode;
using GameEngine::UIElement;
using GameEngine::UIManager;
using GameEngine::WhiteSpace;
using GameEngine::Editor::UndoRedoService;
using GameEngine::operator""_sid;
namespace Debug = GameEngine::Debug;
namespace UI = GameEngine::UI;

constexpr std::string_view kIndirectionMonitorName = "Render/MeshDrawDiag/IndirectionBDAZero";
constexpr std::string_view kIndirectionDisplayName = "MeshDrawDiag/IndirectionBDAZero";
constexpr std::string_view kInstanceDisplayName = "MeshDrawDiag/InstanceBDAZero";
constexpr std::string_view kDrawStreamDisplayName = "MeshDrawDiag/DrawStreamReady";
constexpr std::string_view kSupportsDisplayName = "MeshDrawDiag/SupportsBDA";
constexpr std::string_view kMaxDrawCountDisplayName = "MeshDrawIssued/MaxDrawCount";
constexpr std::string_view kIssuedMaterialDisplayName = "MeshDrawIssued/Material";
constexpr std::string_view kCountDisplayName = "MeshDrawDiag/Count";
constexpr std::string_view kFpsDisplayName = "FPS";
constexpr std::string_view kFpsChartDisplayName = "FPS  \xC2\xB7  sliding 250 ms";
constexpr std::string_view kFrameMsDisplayName = "FrameMs";
constexpr std::string_view kFrameMsChartDisplayName = "FrameMs  \xC2\xB7  per-frame";
constexpr std::string_view kVramDisplayName = "VRAM";
constexpr std::string_view kRenderTimeDisplayName = "Render";
constexpr std::string_view kProcessTimeDisplayName = "Process";
constexpr std::string_view kTrianglesDisplayName = "Triangles";
constexpr std::string_view kHdrActiveDisplayName = "Active";
constexpr std::string_view kTimeGroupExpandedText = "\xE2\x96\xBC Time";
constexpr std::string_view kTimeGroupCollapsedText = "\xE2\x96\xB6 Time";
// The groups that the panel registers itself, in name order after "Time".
constexpr std::array<std::string_view, 7> kRegisteredGroupsAfterTime = {
    {"Audio", "ECS", "HDR", "Memory", "Physics", "Pipeline", "Render"}};

constexpr float kWideMemorySampleBytes = 1023.9f * 1024.0f * 1024.0f;
constexpr float kWideTimeSampleMs = 1000.0f;
constexpr float kNegativeTimeSampleMs = -999.99f;
constexpr float kWideQuantitySample = 100000000.0f;
constexpr float kWidePercentSample = 100.0f;

// Reachable docked panel viewports matching the editor's default and narrow panel layouts.
constexpr uint32_t kDefaultPanelWidthPx = 892;
constexpr uint32_t kDefaultPanelHeightPx = 420;
constexpr uint32_t kNarrowPanelWidthPx = 502;
constexpr uint32_t kNarrowPanelHeightPx = 792;

constexpr float kExpectedCheckboxBoxSizePx = 18.0f;
constexpr float kMinGapBeforeValuePx = 4.0f;
constexpr float kScrolledRowMaxWidthPx = 260.0f;
constexpr float kLayoutTolerancePx = 0.5f;
constexpr float kGlyphSlopPx = 1.0f;
constexpr float kSingleLineMaxGlyphSpanPx = 16.0f;
constexpr float kShortValueMaxWidthPx = 36.0f;
constexpr float kFrameSeconds = 1.0f / 60.0f;
// A drop point at the middle of a strip's width and near its bottom: the panel drops below that strip, on a new row.
constexpr float kDropAcrossFraction = 0.5f;
constexpr float kDropNewRowBelowFraction = 0.9f;
// A click this far inside a chart's left edge picks the oldest sample of its series.
constexpr float kOldestSampleInsetPx = 1.0f;

// "MeshDrawDiag/Ind" (16 letters) + "…" = 17 emitted glyphs; keeps Indirection and Instance distinct.
constexpr size_t kMinDistinctIndirectionGlyphCount = 17;

struct MonitorSeed
{
    std::string_view Name;
    Debug::MonitorType Type;
    float Sample;
    const char* Unit = "";
};

constexpr std::array<MonitorSeed, 32> kSeededMonitors = {{
    // Render group names that fit whole beside their live values at the default 280 px list width.
    {"Render/MeshDrawDiag/Count", Debug::MonitorType::Quantity, 135.0f},
    {"Render/MeshDrawDiag/Material", Debug::MonitorType::Quantity, 0.0f},
    {"Render/MeshDrawDiag/Mesh", Debug::MonitorType::Quantity, 1.0f},
    {"Render/MeshDrawDiag/Reason", Debug::MonitorType::Quantity, 8.0f},
    {"Render/MeshDrawDiag/SlotCount", Debug::MonitorType::Quantity, 6.0f},
    {"Render/MeshDrawDiag/SlotValid", Debug::MonitorType::Quantity, 0.0f},
    {"Render/MeshDrawDiag/View", Debug::MonitorType::Quantity, 2.0f},
    {"Render/MeshDrawIssued/Count", Debug::MonitorType::Quantity, 10442.0f},
    {"Render/MeshDrawIssued/Material", Debug::MonitorType::Quantity, 0.0f},
    {"Render/MeshDrawIssued/Mesh", Debug::MonitorType::Quantity, 1.0f},
    {"Render/MeshDrawIssued/Pass", Debug::MonitorType::Quantity, 1.0f},
    {"Render/MeshDrawIssued/SlotCount", Debug::MonitorType::Quantity, 6.0f},
    {"Render/MeshDrawIssued/View", Debug::MonitorType::Quantity, 2.0f},
    {"Render/MeshPassDiag/Commands", Debug::MonitorType::Quantity, 0.0f},
    {"Render/MeshPassDiag/Count", Debug::MonitorType::Quantity, 5246.0f},
    {"Render/MeshPassDiag/EntityKeys", Debug::MonitorType::Quantity, 2.0f},
    {"Render/MeshPassDiag/Reason", Debug::MonitorType::Quantity, 18.0f},
    {"Render/MeshPassDiag/SlotCount", Debug::MonitorType::Quantity, 6.0f},
    {"Render/MeshPassDiag/View", Debug::MonitorType::Quantity, 2.0f},
    {"Render/SkippedIndirectDraws", Debug::MonitorType::Quantity, 0.0f},
    // Render group names wider than the default 280 px list row even beside a short value.
    {"Render/MeshDrawDiag/DrawStreamReady", Debug::MonitorType::Quantity, 1.0f},
    {"Render/MeshDrawDiag/IndirectionBDAZero", Debug::MonitorType::Quantity, 0.0f},
    {"Render/MeshDrawDiag/InstanceBDAZero", Debug::MonitorType::Quantity, 0.0f},
    {"Render/MeshDrawDiag/SupportsBDA", Debug::MonitorType::Quantity, 1.0f},
    {"Render/MeshDrawIssued/MaxDrawCount", Debug::MonitorType::Quantity, 3.0f},
    // Time, memory, percent, and wide-value monitors covering every FormatValue branch.
    {"Time/FPS", Debug::MonitorType::Quantity, 60.0f, "fps"},
    {"Time/FrameMs", Debug::MonitorType::TimeMs, 16.67f, "ms"},
    {"Memory/VRAM", Debug::MonitorType::Memory, kWideMemorySampleBytes, "bytes"},
    {"Time/Render", Debug::MonitorType::TimeMs, kWideTimeSampleMs, "ms"},
    {"Time/Process", Debug::MonitorType::TimeMs, kNegativeTimeSampleMs, "ms"},
    {"Render/Triangles", Debug::MonitorType::Quantity, kWideQuantitySample},
    {"HDR/Active", Debug::MonitorType::Percent, kWidePercentSample},
}};

constexpr std::array<std::string_view, 21> kExpectedWholeNames = {{
    "FPS",
    "MeshDrawDiag/Count",
    "MeshDrawDiag/Material",
    "MeshDrawDiag/Mesh",
    "MeshDrawDiag/Reason",
    "MeshDrawDiag/SlotCount",
    "MeshDrawDiag/SlotValid",
    "MeshDrawDiag/View",
    "MeshDrawIssued/Count",
    "MeshDrawIssued/Material",
    "MeshDrawIssued/Mesh",
    "MeshDrawIssued/Pass",
    "MeshDrawIssued/SlotCount",
    "MeshDrawIssued/View",
    "MeshPassDiag/Commands",
    "MeshPassDiag/Count",
    "MeshPassDiag/EntityKeys",
    "MeshPassDiag/Reason",
    "MeshPassDiag/SlotCount",
    "MeshPassDiag/View",
    "SkippedIndirectDraws",
}};

constexpr std::array<std::string_view, 5> kEditorSheets = {{
    "Assets/UI/theme/tokens.css",
    "Assets/UI/theme/core.css",
    "Assets/UI/theme/widgets.css",
    GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/ScrollView.css",
    "Assets/UI/panels/MonitorsPanel.css",
}};

UIElement* FindDirectChildByClass(UIElement& parent, const char* className)
{
    for (const auto& child : parent.GetChildren())
    {
        if (child && child->HasClass(className))
            return child.get();
    }
    return nullptr;
}

void CollectByClass(UIElement* root, const char* className, std::vector<UIElement*>& outElements)
{
    if (!root)
        return;
    if (root->HasClass(className))
        outElements.push_back(root);
    for (const auto& child : root->GetChildren())
        CollectByClass(child.get(), className, outElements);
}

UIElement* FindRowByDisplayName(UIElement& root, std::string_view displayName)
{
    std::vector<UIElement*> rows;
    CollectByClass(&root, "monitors-row", rows);
    for (UIElement* row : rows)
    {
        auto* checkbox = dynamic_cast<Checkbox*>(FindDirectChildByClass(*row, "monitors-row-check"));
        if (checkbox && checkbox->GetText() == displayName)
            return row;
    }
    return nullptr;
}

UIElement* FindChartHeaderByDisplayName(UIElement& root, std::string_view displayName)
{
    std::vector<UIElement*> headers;
    CollectByClass(&root, "monitors-chart-header", headers);
    for (UIElement* header : headers)
    {
        auto* nameLabel = dynamic_cast<Label*>(FindDirectChildByClass(*header, "monitors-chart-name"));
        if (nameLabel && nameLabel->GetText() == displayName)
            return header;
    }
    return nullptr;
}

Label* FindGroupHeaderByText(UIElement& root, std::string_view text)
{
    std::vector<UIElement*> headers;
    CollectByClass(&root, "monitors-group-header", headers);
    for (UIElement* header : headers)
    {
        auto* label = dynamic_cast<Label*>(header);
        if (label && label->GetText() == text)
            return label;
    }
    return nullptr;
}

// The group names in the order the list shows their headers; a header reads "<chevron> <group>".
std::vector<std::string> GroupNamesInListOrder(UIElement& root)
{
    std::vector<UIElement*> headers;
    CollectByClass(&root, "monitors-group-header", headers);
    std::vector<std::string> names;
    for (UIElement* header : headers)
    {
        auto* label = dynamic_cast<Label*>(header);
        if (!label)
            continue;
        const std::string text(label->GetText());
        const std::size_t space = text.find(' ');
        names.push_back(space == std::string::npos ? text : text.substr(space + 1));
    }
    return names;
}

Checkbox* FindRowCheckbox(UIElement& root, std::string_view displayName)
{
    UIElement* row = FindRowByDisplayName(root, displayName);
    return row ? dynamic_cast<Checkbox*>(FindDirectChildByClass(*row, "monitors-row-check")) : nullptr;
}

UIElement* FindChartStripByDisplayName(UIElement& root, std::string_view displayName)
{
    UIElement* header = FindChartHeaderByDisplayName(root, displayName);
    return header ? header->GetParent() : nullptr;
}

// The chart names in the order the grid shows the strips.
std::vector<std::string> VisibleChartNames(UIElement& root)
{
    std::vector<std::string> names;
    UIElement* grid = InspectorLayoutTesting::FindByClass(&root, "monitors-charts-grid");
    if (!grid)
        return names;
    for (const auto& child : grid->GetChildren())
    {
        if (!child || !child->HasClass("monitors-chart-strip"))
            continue;
        UIElement* header = FindDirectChildByClass(*child, "monitors-chart-header");
        auto* nameLabel = header ? dynamic_cast<Label*>(FindDirectChildByClass(*header, "monitors-chart-name")) : nullptr;
        names.emplace_back(nameLabel ? nameLabel->GetText() : std::string());
    }
    return names;
}

float CenterX(const UIElement& element)
{
    return element.GetLayoutX() + element.GetLayoutWidth() * 0.5f;
}

float CenterY(const UIElement& element)
{
    return element.GetLayoutY() + element.GetLayoutHeight() * 0.5f;
}

float ContentRightEdge(const UIElement& element)
{
    const ResolvedStyle& resolved = element.GetResolvedStyle();
    return element.GetLayoutX() + element.GetLayoutWidth() - resolved.Layout.Padding.Right -
           resolved.Layout.BorderWidth.Right;
}

struct MonitorsPanelFixture
{
    // First member: destroyed last, after the UIManager releases its GPU buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    GameEngine::Rendering::IDevice* Device = nullptr;
    std::unique_ptr<UIManager> Ui;
    std::unique_ptr<UiRgHarness> Rg;
    MonitorsPanel* Panel = nullptr;
    std::string Diagnostic;
    bool MetricsTouched = false;
    bool PreviousMetricsPaused = false;

    ~MonitorsPanelFixture()
    {
        if (MetricsTouched)
        {
            auto& metrics = Debug::DebugMetrics::Get();
            metrics.ClearAll();
            metrics.SetPaused(PreviousMetricsPaused);
        }
    }

    bool Build(uint32_t viewportWidth, uint32_t viewportHeight)
    {
        Device = SharedHeadlessDevice();
        if (!Device)
        {
            Diagnostic = "no Vulkan device";
            return false;
        }

        GameEngine::EngineCore& engine = GameEngine::EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            GameEngine::ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            if (!engine.Initialize(config))
            {
                Diagnostic = "EngineCore::Initialize failed";
                return false;
            }
        }

        auto& metrics = Debug::DebugMetrics::Get();
        PreviousMetricsPaused = metrics.IsPaused();
        MetricsTouched = true;
        metrics.SetPaused(false);
        for (const MonitorSeed& seed : kSeededMonitors)
        {
            const std::string name(seed.Name);
            metrics.RegisterMonitor(name, seed.Type, seed.Unit);
            metrics.PushSample(name, seed.Sample);
        }

        Ui = std::make_unique<UIManager>(Device);
        Ui->SetLayoutSizeOverride(viewportWidth, viewportHeight);

        if (!InspectorLayoutTesting::AddEditorSheets(*Ui, kEditorSheets, Diagnostic))
            return false;

        auto dockRoot = std::make_unique<UIElement>();
        dockRoot->AddClass("dock-root");
        auto panelOwned = std::make_unique<MonitorsPanel>();
        Panel = panelOwned.get();
        dockRoot->AddChild(std::move(panelOwned));
        Ui->SetRoot(std::move(dockRoot));

        Rg = std::make_unique<UiRgHarness>(Device);
        // Settle initial panel geometry, then advance four updates so RebuildMonitorList runs.
        PumpFrames(3);
        for (int updateStep = 0; updateStep < 4; ++updateStep)
            Panel->Update();
        PumpFrames(4);
        return true;
    }

    void PumpFrames(int frameCount)
    {
        for (int frameIndex = 0; frameIndex < frameCount; ++frameIndex)
        {
            Ui->Update(kFrameSeconds, /*interactive=*/true);
            DriveUiRender(*Ui, *Rg);
        }
    }

    void PressAndRelease(const UIElement& target)
    {
        ClickAt(CenterX(target), CenterY(target));
    }

    void ClickAt(float x, float y)
    {
        Ui->OnMouseMove(x, y);
        PumpFrames(1);
        Ui->OnMouseButton(0, true);
        PumpFrames(1);
        Ui->OnMouseButton(0, false);
        PumpFrames(4);
    }

    void DragTo(const UIElement& handle, float x, float y)
    {
        Ui->OnMouseMove(CenterX(handle), CenterY(handle));
        PumpFrames(1);
        Ui->OnMouseButton(0, true);
        PumpFrames(1);
        Ui->OnMouseMove(x, y);
        PumpFrames(1);
        Ui->OnMouseButton(0, false);
        PumpFrames(4);
    }

    // Checks each monitor in turn, as a click on its row's checkbox does.
    void CheckInOrder(std::initializer_list<std::string_view> displayNames)
    {
        for (const std::string_view displayName : displayNames)
        {
            Checkbox* check = FindRowCheckbox(*Panel, displayName);
            ASSERT_NE(check, nullptr) << "monitor row missing for " << displayName;
            check->SetChecked(true);
        }
        PumpFrames(4);
    }

    void ScrollListToShow(const UIElement& row)
    {
        auto* scroll = dynamic_cast<ScrollView*>(InspectorLayoutTesting::FindByClass(Panel, "monitors-list-scroll"));
        ASSERT_NE(scroll, nullptr);
        const float scrollTop = scroll->GetLayoutY();
        const float scrollHeight = scroll->GetLayoutHeight();
        const float contentY = row.GetLayoutY() + scroll->GetScrollY() - scrollTop;
        const float desiredScrollY = std::max(0.0f, contentY - scrollHeight * 0.5f);
        scroll->SetScrollY(desiredScrollY);
        PumpFrames(3);
    }

    std::string RestPointerAndReadTooltip(const UIElement& target)
    {
        const float centerX = target.GetLayoutX() + target.GetLayoutWidth() * 0.5f;
        const float centerY = target.GetLayoutY() + target.GetLayoutHeight() * 0.5f;
        Ui->OnMouseMove(centerX, centerY);
        constexpr int kHoverSettleFrames = 60;
        PumpFrames(kHoverSettleFrames);

        EXPECT_EQ(Ui->GetHoveredElement(), &target)
            << "pointer did not land on the target element before tooltip readback";

        UIElement* root = Ui->GetRootElement();
        const UIElement* wrapper = root->FindById("ui-tooltip-wrapper"_sid);
        const UIElement* bubble = root->FindById("ui-tooltip"_sid);
        const auto* tooltipLabel = dynamic_cast<const Label*>(root->FindById("ui-tooltip-text"_sid));
        if (!wrapper || !bubble || !tooltipLabel ||
            wrapper->GetResolvedStyle().Layout.DisplayMode == DisplayMode::None ||
            bubble->GetLayoutX() < 0.0f || bubble->GetLayoutY() < 0.0f)
            return {};
        return tooltipLabel->GetText();
    }

    std::vector<UI::UIPrimitive> CollectSlugGlyphs(const UIElement& element) const
    {
        std::vector<UI::UIPrimitive> glyphs;
        for (uint16_t primIndex = 0;; ++primIndex)
        {
            const UI::UIPrimitive* primitive = Ui->PeekPrimitiveForTesting(element, primIndex);
            if (!primitive)
                break;
            if (UI::GetMode(primitive->ModeAndFlags) == UI::PrimitiveMode::Slug)
                glyphs.push_back(*primitive);
        }
        return glyphs;
    }
};

void AssertValueGlyphsFitBox(const MonitorsPanelFixture& fixture,
                             const Label& valueLabel,
                             const UIElement& container,
                             std::string_view expectedText,
                             std::string_view context)
{
    ASSERT_NE(fixture.Ui->GetDefaultFontAtlas(), nullptr);

    const ResolvedStyle& valueStyle = valueLabel.GetResolvedStyle();
    EXPECT_FALSE(valueStyle.Layout.Width.IsPx())
        << context << ": value must size to its own text rather than a fixed px width";
    EXPECT_FLOAT_EQ(valueStyle.Layout.FlexShrink.value_or(GameEngine::kCssInitialFlexShrink), 0.0f)
        << context << ": value must not shrink";
    EXPECT_EQ(valueStyle.Visual.WhiteSpace, WhiteSpace::NoWrap)
        << context << ": value must stay on one line";
    EXPECT_EQ(valueStyle.Visual.TextAlign, TextAlign::Right)
        << context << ": value must remain right-aligned";
    EXPECT_GT(valueLabel.GetLayoutWidth(), 0.0f) << context << ": value collapsed to zero width";
    EXPECT_NEAR(valueLabel.GetLayoutX() + valueLabel.GetLayoutWidth(),
                ContentRightEdge(container),
                kLayoutTolerancePx)
        << context << ": value right edge is not aligned to its container content edge";

    if (!expectedText.empty())
    {
        EXPECT_EQ(valueLabel.GetText(), expectedText) << context;
    }

    EXPECT_FALSE(valueLabel.WasLastRunEllipsized())
        << context << ": value \"" << valueLabel.GetText() << "\" must not be ellipsized";

    const std::vector<UI::UIPrimitive> glyphs = fixture.CollectSlugGlyphs(valueLabel);
    ASSERT_FALSE(glyphs.empty()) << context << ": no glyphs emitted for value \"" << valueLabel.GetText() << "\"";

    const float boxLeft = valueLabel.GetLayoutX() - kGlyphSlopPx;
    const float boxRight = ContentRightEdge(valueLabel) + kGlyphSlopPx;
    const float boxTop = valueLabel.GetLayoutY() - kGlyphSlopPx;
    const float boxBottom = valueLabel.GetLayoutY() + valueLabel.GetLayoutHeight() + kGlyphSlopPx;
    float minGlyphTop = std::numeric_limits<float>::max();
    float maxGlyphBottom = std::numeric_limits<float>::lowest();

    for (const UI::UIPrimitive& glyph : glyphs)
    {
        EXPECT_GE(glyph.X, boxLeft)
            << context << ": value \"" << valueLabel.GetText() << "\" spilled left of the value box";
        EXPECT_LE(glyph.X + glyph.W, boxRight)
            << context << ": value \"" << valueLabel.GetText() << "\" spilled right of the value box";
        EXPECT_GE(glyph.Y, boxTop)
            << context << ": value \"" << valueLabel.GetText() << "\" spilled above the value box";
        EXPECT_LE(glyph.Y + glyph.H, boxBottom)
            << context << ": value \"" << valueLabel.GetText() << "\" wrapped or spilled below the value box";
        minGlyphTop = std::min(minGlyphTop, glyph.Y);
        maxGlyphBottom = std::max(maxGlyphBottom, glyph.Y + glyph.H);
    }

    EXPECT_LE(maxGlyphBottom - minGlyphTop, kSingleLineMaxGlyphSpanPx)
        << context << ": value \"" << valueLabel.GetText() << "\" wrapped onto more than one line";
}

void AssertRowValueGlyphsFitBox(MonitorsPanelFixture& fixture,
                                std::string_view displayName,
                                std::string_view expectedText)
{
    UIElement* row = FindRowByDisplayName(*fixture.Panel, displayName);
    ASSERT_NE(row, nullptr) << "monitor row missing for " << displayName;
    fixture.ScrollListToShow(*row);
    auto* valueLabel = dynamic_cast<Label*>(FindDirectChildByClass(*row, "monitors-row-value"));
    ASSERT_NE(valueLabel, nullptr);
    AssertValueGlyphsFitBox(fixture, *valueLabel, *row, expectedText, displayName);
}

void AssertChartValueGlyphsFitBox(const MonitorsPanelFixture& fixture,
                                  std::string_view chartDisplayName,
                                  std::string_view expectedText)
{
    UIElement* header = FindChartHeaderByDisplayName(*fixture.Panel, chartDisplayName);
    ASSERT_NE(header, nullptr) << "chart header missing for " << chartDisplayName;
    auto* valueLabel = dynamic_cast<Label*>(FindDirectChildByClass(*header, "monitors-chart-value"));
    ASSERT_NE(valueLabel, nullptr);
    AssertValueGlyphsFitBox(fixture, *valueLabel, *header, expectedText, chartDisplayName);
}

void AssertWholeRow(MonitorsPanelFixture& fixture, std::string_view displayName)
{
    ASSERT_NE(fixture.Ui->GetDefaultFontAtlas(), nullptr);
    UIElement* row = FindRowByDisplayName(*fixture.Panel, displayName);
    ASSERT_NE(row, nullptr) << "monitor row missing for " << displayName;
    fixture.ScrollListToShow(*row);

    auto* checkbox = dynamic_cast<Checkbox*>(FindDirectChildByClass(*row, "monitors-row-check"));
    auto* valueLabel = dynamic_cast<Label*>(FindDirectChildByClass(*row, "monitors-row-value"));
    ASSERT_NE(checkbox, nullptr);
    ASSERT_NE(valueLabel, nullptr);
    Label* nameLabel = checkbox->GetLabel();

    AssertValueGlyphsFitBox(fixture, *valueLabel, *row, "", displayName);
    EXPECT_LE(nameLabel->GetLayoutX() + nameLabel->GetLayoutWidth() + kMinGapBeforeValuePx,
              valueLabel->GetLayoutX() + kLayoutTolerancePx)
        << displayName << ": whole row name did not leave a clear gap before the value box";
    EXPECT_FALSE(nameLabel->WasLastRunEllipsized())
        << displayName << " fits beside its value and must stay whole";
}

std::vector<UI::UIPrimitive> AssertEllipsizedRow(MonitorsPanelFixture& fixture, std::string_view displayName)
{
    EXPECT_NE(fixture.Ui->GetDefaultFontAtlas(), nullptr);
    if (!fixture.Ui->GetDefaultFontAtlas())
        return {};

    UIElement* row = FindRowByDisplayName(*fixture.Panel, displayName);
    EXPECT_NE(row, nullptr) << "monitor row missing for " << displayName;
    if (!row)
        return {};
    fixture.ScrollListToShow(*row);

    auto* checkbox = dynamic_cast<Checkbox*>(FindDirectChildByClass(*row, "monitors-row-check"));
    auto* valueLabel = dynamic_cast<Label*>(FindDirectChildByClass(*row, "monitors-row-value"));
    EXPECT_NE(checkbox, nullptr);
    EXPECT_NE(valueLabel, nullptr);
    if (!checkbox || !valueLabel)
        return {};

    UIElement* box = FindDirectChildByClass(*checkbox, "checkbox-box");
    Label* nameLabel = checkbox->GetLabel();
    EXPECT_NE(box, nullptr);
    if (!box)
        return {};

    AssertValueGlyphsFitBox(fixture, *valueLabel, *row, "", displayName);
    EXPECT_LE(nameLabel->GetLayoutX() + nameLabel->GetLayoutWidth() + kMinGapBeforeValuePx,
              valueLabel->GetLayoutX() + kLayoutTolerancePx)
        << displayName << ": label did not leave a clear gap before the value box";
    EXPECT_NEAR(box->GetLayoutWidth(), kExpectedCheckboxBoxSizePx, kLayoutTolerancePx)
        << displayName << ": checkbox box shrank horizontally";

    const ResolvedStyle& labelStyle = nameLabel->GetResolvedStyle();
    EXPECT_EQ(labelStyle.Visual.TextOverflow, TextOverflowMode::Ellipsis);
    EXPECT_EQ(labelStyle.Layout.Overflow, Overflow::Hidden);
    EXPECT_EQ(labelStyle.Visual.WhiteSpace, WhiteSpace::NoWrap);
    EXPECT_TRUE(nameLabel->WasLastRunEllipsized())
        << displayName << ": overflowing monitor name was not ellipsized";

    const std::vector<UI::UIPrimitive> glyphs = fixture.CollectSlugGlyphs(*nameLabel);
    EXPECT_FALSE(glyphs.empty());
    const float labelContentRight = ContentRightEdge(*nameLabel) + kGlyphSlopPx;
    for (const UI::UIPrimitive& glyph : glyphs)
    {
        EXPECT_LE(glyph.X + glyph.W, labelContentRight)
            << displayName << ": emitted glyph quad escaped the monitor label box";
        EXPECT_LT(glyph.X + glyph.W, valueLabel->GetLayoutX())
            << displayName << ": emitted glyph quad overlapped the value box";
    }
    return glyphs;
}

} // namespace

TEST(MonitorsPanelTests, FormattedValuesSizeToTextOnOneLineWithoutClippingOrWrapping)
{
    MonitorsPanelFixture fixture;
    if (!fixture.Build(kDefaultPanelWidthPx, kDefaultPanelHeightPx))
        GTEST_SKIP() << fixture.Diagnostic;

    UIElement* listHeader = InspectorLayoutTesting::FindByClass(fixture.Panel, "monitors-list-header");
    ASSERT_NE(listHeader, nullptr);
    auto* headerValue = dynamic_cast<Label*>(FindDirectChildByClass(*listHeader, "monitors-list-header-value"));
    ASSERT_NE(headerValue, nullptr);
    AssertValueGlyphsFitBox(fixture, *headerValue, *listHeader, "Value", "list-header-value");

    AssertRowValueGlyphsFitBox(fixture, kVramDisplayName, "1023.9 MB");
    AssertRowValueGlyphsFitBox(fixture, kRenderTimeDisplayName, "1000.00 ms");
    AssertRowValueGlyphsFitBox(fixture, kProcessTimeDisplayName, "-999.99 ms");
    AssertRowValueGlyphsFitBox(fixture, kTrianglesDisplayName, "100000000");
    AssertRowValueGlyphsFitBox(fixture, kHdrActiveDisplayName, "100.0%");
    AssertRowValueGlyphsFitBox(fixture, kFpsDisplayName, "60.00");

    UIElement* fpsRow = FindRowByDisplayName(*fixture.Panel, kFpsDisplayName);
    UIElement* renderRow = FindRowByDisplayName(*fixture.Panel, kRenderTimeDisplayName);
    ASSERT_NE(fpsRow, nullptr);
    ASSERT_NE(renderRow, nullptr);
    auto* fpsVal = dynamic_cast<Label*>(FindDirectChildByClass(*fpsRow, "monitors-row-value"));
    auto* renderVal = dynamic_cast<Label*>(FindDirectChildByClass(*renderRow, "monitors-row-value"));
    ASSERT_NE(fpsVal, nullptr);
    ASSERT_NE(renderVal, nullptr);
    EXPECT_LT(fpsVal->GetLayoutWidth(), renderVal->GetLayoutWidth())
        << "short value should occupy less horizontal room than wide value";
    EXPECT_NEAR(fpsVal->GetLayoutX() + fpsVal->GetLayoutWidth(),
                renderVal->GetLayoutX() + renderVal->GetLayoutWidth(),
                kLayoutTolerancePx)
        << "value right edges must line up across rows of different value widths";

    auto* listScroll = dynamic_cast<ScrollView*>(InspectorLayoutTesting::FindByClass(fixture.Panel, "monitors-list-scroll"));
    ASSERT_NE(listScroll, nullptr);
    UIElement* verticalBar = listScroll->GetVerticalScrollbar();
    ASSERT_NE(verticalBar, nullptr);
    EXPECT_NE(verticalBar->GetResolvedStyle().Layout.DisplayMode, DisplayMode::None)
        << "default monitor count must show the vertical scrollbar";
    EXPECT_NEAR(headerValue->GetLayoutX() + headerValue->GetLayoutWidth(),
                fpsVal->GetLayoutX() + fpsVal->GetLayoutWidth(),
                kLayoutTolerancePx)
        << "list header 'Value' right edge must align with row value right edges while the vertical scrollbar shows";

    // Open charts for wide values and verify chart header values follow the same own-width rule.
    for (const std::string_view displayName : {kVramDisplayName, kRenderTimeDisplayName, kTrianglesDisplayName})
    {
        UIElement* row = FindRowByDisplayName(*fixture.Panel, displayName);
        ASSERT_NE(row, nullptr);
        auto* check = dynamic_cast<Checkbox*>(FindDirectChildByClass(*row, "monitors-row-check"));
        ASSERT_NE(check, nullptr);
        check->SetChecked(true);
    }
    fixture.Panel->Update();
    fixture.PumpFrames(4);

    AssertChartValueGlyphsFitBox(fixture, kVramDisplayName, "1023.9 MB");
    AssertChartValueGlyphsFitBox(fixture, kRenderTimeDisplayName, "1000.00 ms");
    AssertChartValueGlyphsFitBox(fixture, kTrianglesDisplayName, "100000000");

    // Wide value on a long overflowing row must still fit on one line while the name ellipsizes.
    Debug::DebugMetrics::Get().PushSample(std::string(kIndirectionMonitorName), kWideQuantitySample);
    fixture.Panel->Update();
    fixture.PumpFrames(4);
    AssertRowValueGlyphsFitBox(fixture, kIndirectionDisplayName, "100000000");
    (void)AssertEllipsizedRow(fixture, kIndirectionDisplayName);
}

TEST(MonitorsPanelTests, DefaultListWidthKeepsBaseWholeNamesWholeAndEllipsizesOnlyOverflowingRows)
{
    MonitorsPanelFixture fixture;
    if (!fixture.Build(kDefaultPanelWidthPx, kDefaultPanelHeightPx))
        GTEST_SKIP() << fixture.Diagnostic;
    ASSERT_NE(fixture.Ui->GetDefaultFontAtlas(), nullptr);

    UIElement* sampleRow = FindRowByDisplayName(*fixture.Panel, kFpsDisplayName);
    ASSERT_NE(sampleRow, nullptr);
    EXPECT_LT(sampleRow->GetLayoutWidth(), kScrolledRowMaxWidthPx)
        << "default panel height must exercise the scrolled list width with vertical scrollbar active";

    for (const std::string_view wholeName : kExpectedWholeNames)
        AssertWholeRow(fixture, wholeName);

    const std::vector<UI::UIPrimitive> indirectionGlyphs = AssertEllipsizedRow(fixture, kIndirectionDisplayName);
    const std::vector<UI::UIPrimitive> instanceGlyphs = AssertEllipsizedRow(fixture, kInstanceDisplayName);
    (void)AssertEllipsizedRow(fixture, kDrawStreamDisplayName);
    (void)AssertEllipsizedRow(fixture, kSupportsDisplayName);
    (void)AssertEllipsizedRow(fixture, kMaxDrawCountDisplayName);

    EXPECT_GE(indirectionGlyphs.size(), kMinDistinctIndirectionGlyphCount)
        << "IndirectionBDAZero lost its distinguishing letters before the ellipsis";
    EXPECT_GE(instanceGlyphs.size(), kMinDistinctIndirectionGlyphCount)
        << "InstanceBDAZero lost its distinguishing letters before the ellipsis";
}

TEST(MonitorsPanelTests, TooltipOpensOnlyOnEllipsizedNames)
{
    MonitorsPanelFixture fixture;
    if (!fixture.Build(kNarrowPanelWidthPx, kNarrowPanelHeightPx))
        GTEST_SKIP() << fixture.Diagnostic;
    ASSERT_NE(fixture.Ui->GetDefaultFontAtlas(), nullptr);

    UIElement* longRow = FindRowByDisplayName(*fixture.Panel, kIndirectionDisplayName);
    UIElement* countRow = FindRowByDisplayName(*fixture.Panel, kCountDisplayName);
    UIElement* issuedMaterialRow = FindRowByDisplayName(*fixture.Panel, kIssuedMaterialDisplayName);
    UIElement* fpsRow = FindRowByDisplayName(*fixture.Panel, kFpsDisplayName);
    ASSERT_NE(longRow, nullptr);
    ASSERT_NE(countRow, nullptr);
    ASSERT_NE(issuedMaterialRow, nullptr);
    ASSERT_NE(fpsRow, nullptr);

    auto* longCheckbox = dynamic_cast<Checkbox*>(FindDirectChildByClass(*longRow, "monitors-row-check"));
    auto* countCheckbox = dynamic_cast<Checkbox*>(FindDirectChildByClass(*countRow, "monitors-row-check"));
    auto* issuedMaterialCheckbox =
        dynamic_cast<Checkbox*>(FindDirectChildByClass(*issuedMaterialRow, "monitors-row-check"));
    auto* fpsCheckbox = dynamic_cast<Checkbox*>(FindDirectChildByClass(*fpsRow, "monitors-row-check"));
    ASSERT_NE(longCheckbox, nullptr);
    ASSERT_NE(countCheckbox, nullptr);
    ASSERT_NE(issuedMaterialCheckbox, nullptr);
    ASSERT_NE(fpsCheckbox, nullptr);

    // Check the long monitor so its narrow chart strip is also created for chart-header tooltip checks.
    longCheckbox->SetChecked(true);
    fixture.PumpFrames(4);

    // Whole row at the top of the list shows no tooltip.
    EXPECT_FALSE(fpsCheckbox->GetLabel()->WasLastRunEllipsized());
    EXPECT_TRUE(fixture.RestPointerAndReadTooltip(*fpsCheckbox->GetLabel()).empty())
        << "un-cut FPS row must not open a tooltip";

    // Scroll Render rows into view: cut row opens its full display text; whole rows open none.
    fixture.ScrollListToShow(*longRow);
    ASSERT_TRUE(longCheckbox->GetLabel()->WasLastRunEllipsized());
    EXPECT_EQ(fixture.RestPointerAndReadTooltip(*longCheckbox->GetLabel()), kIndirectionDisplayName);

    fixture.ScrollListToShow(*countRow);
    ASSERT_FALSE(countCheckbox->GetLabel()->WasLastRunEllipsized());
    EXPECT_TRUE(fixture.RestPointerAndReadTooltip(*countCheckbox->GetLabel()).empty())
        << "un-cut MeshDrawDiag/Count row must not open a tooltip";

    fixture.ScrollListToShow(*issuedMaterialRow);
    ASSERT_FALSE(issuedMaterialCheckbox->GetLabel()->WasLastRunEllipsized());
    EXPECT_TRUE(fixture.RestPointerAndReadTooltip(*issuedMaterialCheckbox->GetLabel()).empty())
        << "un-cut MeshDrawIssued/Material row must not open a tooltip";

    // Chart headers at narrow width: cut long header opens tooltip; whole FPS header opens none.
    UIElement* longChartHeader = FindChartHeaderByDisplayName(*fixture.Panel, kIndirectionDisplayName);
    UIElement* fpsChartHeader = FindChartHeaderByDisplayName(*fixture.Panel, kFpsChartDisplayName);
    ASSERT_NE(longChartHeader, nullptr);
    ASSERT_NE(fpsChartHeader, nullptr);
    auto* longChartName = dynamic_cast<Label*>(FindDirectChildByClass(*longChartHeader, "monitors-chart-name"));
    auto* fpsChartName = dynamic_cast<Label*>(FindDirectChildByClass(*fpsChartHeader, "monitors-chart-name"));
    ASSERT_NE(longChartName, nullptr);
    ASSERT_NE(fpsChartName, nullptr);

    ASSERT_TRUE(longChartName->WasLastRunEllipsized());
    EXPECT_EQ(fixture.RestPointerAndReadTooltip(*longChartName), kIndirectionDisplayName);

    ASSERT_FALSE(fpsChartName->WasLastRunEllipsized());
    EXPECT_TRUE(fixture.RestPointerAndReadTooltip(*fpsChartName).empty())
        << "un-cut FPS chart header must not open a tooltip";
}

TEST(MonitorsPanelTests, ChartHeadersSizeValueToTextAndEllipsizeNameOnlyWhenNeeded)
{
    {
        MonitorsPanelFixture narrowFixture;
        if (!narrowFixture.Build(kNarrowPanelWidthPx, kNarrowPanelHeightPx))
            GTEST_SKIP() << narrowFixture.Diagnostic;
        ASSERT_NE(narrowFixture.Ui->GetDefaultFontAtlas(), nullptr);

        UIElement* frameMsRow = FindRowByDisplayName(*narrowFixture.Panel, kFrameMsDisplayName);
        UIElement* longRow = FindRowByDisplayName(*narrowFixture.Panel, kIndirectionDisplayName);
        ASSERT_NE(frameMsRow, nullptr);
        ASSERT_NE(longRow, nullptr);
        auto* frameMsCheck = dynamic_cast<Checkbox*>(FindDirectChildByClass(*frameMsRow, "monitors-row-check"));
        auto* longCheck = dynamic_cast<Checkbox*>(FindDirectChildByClass(*longRow, "monitors-row-check"));
        ASSERT_NE(frameMsCheck, nullptr);
        ASSERT_NE(longCheck, nullptr);
        frameMsCheck->SetChecked(true);
        longCheck->SetChecked(true);
        narrowFixture.Panel->Update();
        narrowFixture.PumpFrames(4);

        UIElement* fpsHeader = FindChartHeaderByDisplayName(*narrowFixture.Panel, kFpsChartDisplayName);
        UIElement* frameMsHeader = FindChartHeaderByDisplayName(*narrowFixture.Panel, kFrameMsChartDisplayName);
        UIElement* longHeader = FindChartHeaderByDisplayName(*narrowFixture.Panel, kIndirectionDisplayName);
        ASSERT_NE(fpsHeader, nullptr);
        ASSERT_NE(frameMsHeader, nullptr);
        ASSERT_NE(longHeader, nullptr);

        auto* fpsName = dynamic_cast<Label*>(FindDirectChildByClass(*fpsHeader, "monitors-chart-name"));
        auto* fpsValue = dynamic_cast<Label*>(FindDirectChildByClass(*fpsHeader, "monitors-chart-value"));
        auto* frameMsName = dynamic_cast<Label*>(FindDirectChildByClass(*frameMsHeader, "monitors-chart-name"));
        auto* frameMsValue = dynamic_cast<Label*>(FindDirectChildByClass(*frameMsHeader, "monitors-chart-value"));
        auto* longName = dynamic_cast<Label*>(FindDirectChildByClass(*longHeader, "monitors-chart-name"));
        auto* longValue = dynamic_cast<Label*>(FindDirectChildByClass(*longHeader, "monitors-chart-value"));
        ASSERT_NE(fpsName, nullptr);
        ASSERT_NE(fpsValue, nullptr);
        ASSERT_NE(frameMsName, nullptr);
        ASSERT_NE(frameMsValue, nullptr);
        ASSERT_NE(longName, nullptr);
        ASSERT_NE(longValue, nullptr);

        AssertValueGlyphsFitBox(narrowFixture, *fpsValue, *fpsHeader, "60.00", "narrow-fps-chart");
        EXPECT_FALSE(fpsName->WasLastRunEllipsized()) << "FPS chart header must stay whole in the narrow strip";

        AssertValueGlyphsFitBox(narrowFixture, *frameMsValue, *frameMsHeader, "16.67 ms", "narrow-framems-chart");
        EXPECT_FALSE(frameMsName->WasLastRunEllipsized()) << "FrameMs chart header must stay whole in the narrow strip";

        AssertValueGlyphsFitBox(narrowFixture, *longValue, *longHeader, "0.00", "narrow-long-chart");
        EXPECT_LT(longValue->GetLayoutWidth(), kShortValueMaxWidthPx)
            << "narrow chart value '0.00' must size to its own text without reserving extra empty width";
        EXPECT_NEAR(longName->GetLayoutX() + longName->GetLayoutWidth() + kMinGapBeforeValuePx,
                    longValue->GetLayoutX(),
                    kLayoutTolerancePx)
            << "ellipsized narrow chart name must use all remaining width up to the 4 px gutter";
        EXPECT_EQ(longName->GetResolvedStyle().Visual.TextOverflow, TextOverflowMode::Ellipsis);
        EXPECT_TRUE(longName->WasLastRunEllipsized());
        const std::vector<UI::UIPrimitive> glyphs = narrowFixture.CollectSlugGlyphs(*longName);
        ASSERT_FALSE(glyphs.empty());
        for (const UI::UIPrimitive& glyph : glyphs)
            EXPECT_LT(glyph.X + glyph.W, longValue->GetLayoutX());
    }

    {
        MonitorsPanelFixture defaultFixture;
        if (!defaultFixture.Build(kDefaultPanelWidthPx, kDefaultPanelHeightPx))
            GTEST_SKIP() << defaultFixture.Diagnostic;
        ASSERT_NE(defaultFixture.Ui->GetDefaultFontAtlas(), nullptr);

        UIElement* longRow = FindRowByDisplayName(*defaultFixture.Panel, kIndirectionDisplayName);
        ASSERT_NE(longRow, nullptr);
        auto* longCheck = dynamic_cast<Checkbox*>(FindDirectChildByClass(*longRow, "monitors-row-check"));
        ASSERT_NE(longCheck, nullptr);
        longCheck->SetChecked(true);
        defaultFixture.Panel->Update();
        defaultFixture.PumpFrames(4);

        UIElement* longHeader = FindChartHeaderByDisplayName(*defaultFixture.Panel, kIndirectionDisplayName);
        ASSERT_NE(longHeader, nullptr);
        auto* longName = dynamic_cast<Label*>(FindDirectChildByClass(*longHeader, "monitors-chart-name"));
        auto* longValue = dynamic_cast<Label*>(FindDirectChildByClass(*longHeader, "monitors-chart-value"));
        ASSERT_NE(longName, nullptr);
        ASSERT_NE(longValue, nullptr);

        AssertValueGlyphsFitBox(defaultFixture, *longValue, *longHeader, "0.00", "default-two-column-long-chart");
        EXPECT_FALSE(longName->WasLastRunEllipsized())
            << "MeshDrawDiag/IndirectionBDAZero chart header must stay whole in the default two-column chart strip";
    }
}

TEST(MonitorsPanelTests, ClickingAGroupHeaderCollapsesAndExpandsItsRows)
{
    MonitorsPanelFixture fixture;
    if (!fixture.Build(kDefaultPanelWidthPx, kDefaultPanelHeightPx))
        GTEST_SKIP() << fixture.Diagnostic;

    Label* header = FindGroupHeaderByText(*fixture.Panel, kTimeGroupExpandedText);
    ASSERT_NE(header, nullptr);
    ASSERT_NE(FindRowByDisplayName(*fixture.Panel, kFpsDisplayName), nullptr);

    fixture.PressAndRelease(*header);
    EXPECT_EQ(FindRowByDisplayName(*fixture.Panel, kFpsDisplayName), nullptr) << "a collapsed group must hide its rows";
    EXPECT_NE(FindRowByDisplayName(*fixture.Panel, kVramDisplayName), nullptr)
        << "collapsing one group must keep the rows of the other groups";

    header = FindGroupHeaderByText(*fixture.Panel, kTimeGroupCollapsedText);
    ASSERT_NE(header, nullptr) << "a collapsed group must show the collapsed chevron";
    fixture.PressAndRelease(*header);
    EXPECT_NE(FindRowByDisplayName(*fixture.Panel, kFpsDisplayName), nullptr) << "an expanded group must show its rows again";
    EXPECT_NE(FindGroupHeaderByText(*fixture.Panel, kTimeGroupExpandedText), nullptr);
}

TEST(MonitorsPanelTests, UndoAndRedoOfChecksKeepTheChartsInCheckOrder)
{
    UndoRedoService undo;
    MonitorsPanelFixture fixture;
    if (!fixture.Build(kDefaultPanelWidthPx, kDefaultPanelHeightPx))
        GTEST_SKIP() << fixture.Diagnostic;
    fixture.Panel->SetUndoRedoService(&undo);

    // "Memory/VRAM" sorts before "Time/Render", so the check order is not the name order.
    fixture.CheckInOrder({kRenderTimeDisplayName, kVramDisplayName});
    const std::vector<std::string> checkOrder = {
        std::string(kFpsChartDisplayName), std::string(kRenderTimeDisplayName), std::string(kVramDisplayName)};
    ASSERT_EQ(VisibleChartNames(*fixture.Panel), checkOrder);
    const Checkbox* renderCheck = FindRowCheckbox(*fixture.Panel, kRenderTimeDisplayName);
    const Checkbox* vramCheck = FindRowCheckbox(*fixture.Panel, kVramDisplayName);
    ASSERT_NE(renderCheck, nullptr);
    ASSERT_NE(vramCheck, nullptr);

    undo.Undo();
    undo.Undo();
    fixture.PumpFrames(4);
    EXPECT_EQ(VisibleChartNames(*fixture.Panel), std::vector<std::string>{std::string(kFpsChartDisplayName)});
    EXPECT_FALSE(renderCheck->IsChecked());
    EXPECT_FALSE(vramCheck->IsChecked());

    undo.Redo();
    undo.Redo();
    fixture.PumpFrames(4);
    EXPECT_EQ(VisibleChartNames(*fixture.Panel), checkOrder) << "redo must show the charts in the order they were checked";
    EXPECT_TRUE(renderCheck->IsChecked());
    EXPECT_TRUE(vramCheck->IsChecked());
}

TEST(MonitorsPanelTests, ADropOnANewRowStartsARowThatUndoRemovesAndRedoRestores)
{
    UndoRedoService undo;
    MonitorsPanelFixture fixture;
    if (!fixture.Build(kDefaultPanelWidthPx, kDefaultPanelHeightPx))
        GTEST_SKIP() << fixture.Diagnostic;
    fixture.Panel->SetUndoRedoService(&undo);

    fixture.CheckInOrder({kRenderTimeDisplayName, kVramDisplayName});
    const std::vector<std::string> checkOrder = {
        std::string(kFpsChartDisplayName), std::string(kRenderTimeDisplayName), std::string(kVramDisplayName)};
    ASSERT_EQ(VisibleChartNames(*fixture.Panel), checkOrder);

    // Drag the FPS chart below the VRAM chart, which is not its neighbor, so the drop is not a swap.
    UIElement* fpsHeader = FindChartHeaderByDisplayName(*fixture.Panel, kFpsChartDisplayName);
    UIElement* vramStrip = FindChartStripByDisplayName(*fixture.Panel, kVramDisplayName);
    ASSERT_NE(fpsHeader, nullptr);
    ASSERT_NE(vramStrip, nullptr);
    fixture.DragTo(*fpsHeader,
                   vramStrip->GetLayoutX() + vramStrip->GetLayoutWidth() * kDropAcrossFraction,
                   vramStrip->GetLayoutY() + vramStrip->GetLayoutHeight() * kDropNewRowBelowFraction);

    const std::vector<std::string> droppedOrder = {
        std::string(kRenderTimeDisplayName), std::string(kVramDisplayName), std::string(kFpsChartDisplayName)};
    ASSERT_EQ(VisibleChartNames(*fixture.Panel), droppedOrder);
    UIElement* fpsStrip = FindChartStripByDisplayName(*fixture.Panel, kFpsChartDisplayName);
    ASSERT_NE(fpsStrip, nullptr);
    EXPECT_TRUE(fpsStrip->HasClass("row-break")) << "a drop on a new row must start a row at the dropped chart";

    undo.Undo();
    fixture.PumpFrames(4);
    EXPECT_EQ(VisibleChartNames(*fixture.Panel), checkOrder);
    EXPECT_FALSE(fpsStrip->HasClass("row-break")) << "undo must remove the row that the drop started";

    undo.Redo();
    fixture.PumpFrames(4);
    EXPECT_EQ(VisibleChartNames(*fixture.Panel), droppedOrder);
    EXPECT_TRUE(fpsStrip->HasClass("row-break")) << "redo must start the row again";
}

TEST(MonitorsPanelTests, UncheckingTheChartThatStartsARowStartsTheRowAtTheNextChart)
{
    MonitorsPanelFixture fixture;
    if (!fixture.Build(kDefaultPanelWidthPx, kDefaultPanelHeightPx))
        GTEST_SKIP() << fixture.Diagnostic;

    // Drop the FPS chart below the VRAM chart, on a new row, then add a chart after it.
    fixture.CheckInOrder({kRenderTimeDisplayName, kVramDisplayName});
    UIElement* fpsHeader = FindChartHeaderByDisplayName(*fixture.Panel, kFpsChartDisplayName);
    UIElement* vramStrip = FindChartStripByDisplayName(*fixture.Panel, kVramDisplayName);
    ASSERT_NE(fpsHeader, nullptr);
    ASSERT_NE(vramStrip, nullptr);
    fixture.DragTo(*fpsHeader,
                   vramStrip->GetLayoutX() + vramStrip->GetLayoutWidth() * kDropAcrossFraction,
                   vramStrip->GetLayoutY() + vramStrip->GetLayoutHeight() * kDropNewRowBelowFraction);
    fixture.CheckInOrder({kTrianglesDisplayName});
    ASSERT_EQ(VisibleChartNames(*fixture.Panel),
              (std::vector<std::string>{std::string(kRenderTimeDisplayName), std::string(kVramDisplayName),
                                        std::string(kFpsChartDisplayName), std::string(kTrianglesDisplayName)}));
    UIElement* trianglesStrip = FindChartStripByDisplayName(*fixture.Panel, kTrianglesDisplayName);
    ASSERT_NE(trianglesStrip, nullptr);
    ASSERT_FALSE(trianglesStrip->HasClass("row-break"));

    Checkbox* fpsCheck = FindRowCheckbox(*fixture.Panel, kFpsDisplayName);
    ASSERT_NE(fpsCheck, nullptr);
    fpsCheck->SetChecked(false);
    fixture.PumpFrames(4);

    EXPECT_EQ(VisibleChartNames(*fixture.Panel),
              (std::vector<std::string>{std::string(kRenderTimeDisplayName), std::string(kVramDisplayName),
                                        std::string(kTrianglesDisplayName)}));
    EXPECT_TRUE(trianglesStrip->HasClass("row-break"))
        << "the chart after an unchecked row-start chart must start that row";
}

TEST(MonitorsPanelTests, UndoOfAnUncheckPutsTheChartBackInItsPlace)
{
    UndoRedoService undo;
    MonitorsPanelFixture fixture;
    if (!fixture.Build(kDefaultPanelWidthPx, kDefaultPanelHeightPx))
        GTEST_SKIP() << fixture.Diagnostic;
    fixture.Panel->SetUndoRedoService(&undo);

    fixture.CheckInOrder({kRenderTimeDisplayName, kVramDisplayName});
    const std::vector<std::string> checkOrder = {
        std::string(kFpsChartDisplayName), std::string(kRenderTimeDisplayName), std::string(kVramDisplayName)};
    const std::vector<std::string> withoutRender = {std::string(kFpsChartDisplayName), std::string(kVramDisplayName)};
    ASSERT_EQ(VisibleChartNames(*fixture.Panel), checkOrder);

    Checkbox* renderCheck = FindRowCheckbox(*fixture.Panel, kRenderTimeDisplayName);
    ASSERT_NE(renderCheck, nullptr);
    renderCheck->SetChecked(false);
    fixture.PumpFrames(4);
    ASSERT_EQ(VisibleChartNames(*fixture.Panel), withoutRender);

    undo.Undo();
    fixture.PumpFrames(4);
    EXPECT_EQ(VisibleChartNames(*fixture.Panel), checkOrder) << "undo must put the chart back between its old neighbors";
    EXPECT_TRUE(renderCheck->IsChecked());

    undo.Redo();
    fixture.PumpFrames(4);
    EXPECT_EQ(VisibleChartNames(*fixture.Panel), withoutRender);
    EXPECT_FALSE(renderCheck->IsChecked());
}

TEST(MonitorsPanelTests, ClickingAChartShowsTheValueOfTheClickedSample)
{
    MonitorsPanelFixture fixture;
    if (!fixture.Build(kDefaultPanelWidthPx, kDefaultPanelHeightPx))
        GTEST_SKIP() << fixture.Diagnostic;

    // The Render series is exactly [250, 4]: the live value is 4 ms and the oldest sample is 250 ms.
    auto& metrics = Debug::DebugMetrics::Get();
    metrics.ClearAll();
    metrics.PushSample("Time/Render", 250.0f);
    metrics.PushSample("Time/Render", 4.0f);
    fixture.CheckInOrder({kRenderTimeDisplayName});
    fixture.Panel->Update();
    fixture.PumpFrames(2);
    UIElement* renderHeader = FindChartHeaderByDisplayName(*fixture.Panel, kRenderTimeDisplayName);
    ASSERT_NE(renderHeader, nullptr);
    auto* renderValue = dynamic_cast<Label*>(FindDirectChildByClass(*renderHeader, "monitors-chart-value"));
    ASSERT_NE(renderValue, nullptr);
    ASSERT_EQ(renderValue->GetText(), "4.00 ms");

    UIElement* renderChart = FindDirectChildByClass(*renderHeader->GetParent(), "monitors-chart");
    ASSERT_NE(renderChart, nullptr);
    fixture.ClickAt(renderChart->GetLayoutX() + kOldestSampleInsetPx, CenterY(*renderChart));
    fixture.Panel->Update();
    fixture.PumpFrames(2);

    EXPECT_TRUE(metrics.IsPaused()) << "a click on a chart must pause the monitors";
    EXPECT_EQ(renderValue->GetText(), "250.00 ms") << "a paused chart must show the sample under the cursor";
}

TEST(MonitorsPanelTests, TheMonitorListShowsTheTimeGroupFirstThenTheOtherGroupsByName)
{
    MonitorsPanelFixture fixture;
    if (!fixture.Build(kDefaultPanelWidthPx, kDefaultPanelHeightPx))
        GTEST_SKIP() << fixture.Diagnostic;

    const std::vector<std::string> groups = GroupNamesInListOrder(*fixture.Panel);
    ASSERT_FALSE(groups.empty());
    EXPECT_EQ(groups.front(), "Time");
    std::size_t previousIndex = 0;
    for (const std::string_view group : kRegisteredGroupsAfterTime)
    {
        const auto found = std::find(groups.begin(), groups.end(), group);
        ASSERT_NE(found, groups.end()) << "group header missing for " << group;
        const auto index = static_cast<std::size_t>(found - groups.begin());
        EXPECT_GT(index, previousIndex) << group << " must follow the groups before it in name order";
        previousIndex = index;
    }
}
