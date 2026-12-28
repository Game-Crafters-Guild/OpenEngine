// After warm-up, a frame that lays out a tree whose structure did not change makes no heap allocation,
// in the engine's layout code and in Yoga (linked into Engine.dll). Update lays out on its calling thread.
// AStructuralChangeIsCountedInsideTheLayoutLibrary is the positive control: keep it.
#include <gtest/gtest.h>

#include "UIRgTestHarness.h"

#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/Device.h"
#include "UI/Controls/Label.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/StyleProperties.h"

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>

using namespace GameEngine;

namespace
{

constexpr float kFrameSeconds = 0.016f;
constexpr uint32_t kViewportHeight = 720;
constexpr uint32_t kNarrowViewport = 1000;
constexpr uint32_t kWideViewport = 1100;
constexpr int kRows = 12;
constexpr int kCellsPerRow = 4;
// Each change runs both ways this many times before the window, and again inside it.
constexpr int kWarmChanges = 4;
constexpr int kMeasuredChanges = 8;
constexpr float kTolerancePx = 0.5f;

// Rows that wrap their cells, cells sized in percent, a column inside each cell, a label, and the
// #9727 shape: a content-sized container that flexes beside a fixed item and holds a percent basis.
constexpr const char* kSheet = R"(
#root { display: flex; flex-direction: column; width: 100%; height: 100%; }
.row { display: flex; flex-direction: row; flex-wrap: wrap; column-gap: 4px; row-gap: 2px; padding: 2px; }
.cell { display: flex; flex-direction: column; width: 24%; min-width: 120px; padding: 2px; }
.caption { font-size: 14px; white-space: nowrap; align-self: flex-start; }
.bar { width: 50%; height: 6px; }
.line { display: flex; flex-direction: row; height: 12px; }
.fixed { flex: 0 0 40px; height: 12px; }
.grow { display: flex; flex-direction: row; flex: 1 0 auto; }
.share { flex: 0 0 50%; height: 12px; }
.fill { flex: 1 1 0%; height: 12px; }
)";

UIElement* AddBox(UIElement* parent, const char* className)
{
    auto box = std::make_unique<UIElement>();
    UIElement* raw = box.get();
    raw->AddClass(className);
    parent->AddChild(std::move(box));
    return raw;
}

Label* AddCaption(UIElement* parent, const std::string& text)
{
    auto label = std::make_unique<Label>();
    Label* raw = label.get();
    raw->AddClass("caption");
    raw->SetText(text);
    parent->AddChild(std::move(label));
    return raw;
}

// 397 elements: the root, 12 rows, and 4 cells per row. Each cell holds a caption, a bar and a line;
// the line holds a fixed box and a box with 2 children, so a cell is 8 elements.
struct TreeFixture
{
    std::unique_ptr<Rendering::IDevice> Device;
    std::unique_ptr<UIManager> Ui;
    UIElement* Root = nullptr;
    UIElement* FirstRow = nullptr;
    UIElement* ResizedBar = nullptr;
    Label* RetextedCaption = nullptr;
    int ElementCount = 0;

    bool Init()
    {
        Device = MakeHeadlessDevice();
        if (!Device)
            return false;
        UIRegistration::RegisterBuiltInControls();

        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        Root = root.get();
        ElementCount = 1;
        for (int row = 0; row < kRows; ++row)
        {
            UIElement* rowElement = AddBox(Root, "row");
            if (row == 0)
                FirstRow = rowElement;
            ++ElementCount;
            for (int cell = 0; cell < kCellsPerRow; ++cell)
            {
                UIElement* cellElement = AddBox(rowElement, "cell");
                Label* caption =
                    AddCaption(cellElement, "Row " + std::to_string(row) + " cell " + std::to_string(cell));
                UIElement* bar = AddBox(cellElement, "bar");
                UIElement* line = AddBox(cellElement, "line");
                AddBox(line, "fixed");
                UIElement* grow = AddBox(line, "grow");
                AddBox(grow, "share");
                AddBox(grow, "fill");
                ElementCount += 8;
                if (row == kRows / 2 && cell == 1)
                    ResizedBar = bar;
                if (row == kRows / 3 && cell == 2)
                    RetextedCaption = caption;
            }
        }

        Ui = std::make_unique<UIManager>(Device.get());
        Ui->SetRoot(std::move(root));
        Stylesheet sheet{};
        if (!UIParsing::CSSParser::ParseStylesFromString(kSheet, sheet))
            return false;
        Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
        Ui->SetLayoutSizeOverride(kNarrowViewport, kViewportHeight);
        Frame();
        Frame();
        return true;
    }

    void Frame() { Ui->Update(kFrameSeconds, /*interactive=*/false); }
};

// Both texts fit the small-string buffer, so the label's own copy of its text never allocates.
const std::string kShortText = "Short";
const std::string kLongText = "Longer caption";

// The changes that a frame lays out. Each one flips between two states, so both are warm.
void ResizeBar(TreeFixture& f, int i)
{
    f.ResizedBar->Style().Set(Style::Width, StyleLength::Px(i % 2 == 0 ? 30.0f : 60.0f));
}

void RetextCaption(TreeFixture& f, int i)
{
    f.RetextedCaption->SetText(i % 2 == 0 ? kShortText : kLongText);
}

void ResizeViewport(TreeFixture& f, int i)
{
    f.Ui->SetLayoutSizeOverride(i % 2 == 0 ? kWideViewport : kNarrowViewport, kViewportHeight);
}

void NoChange(TreeFixture&, int) {}

// Warms the change both ways, then counts the frames that lay it out.
std::uint64_t AllocationsPerChangedFrame(TreeFixture& f, void (*change)(TreeFixture&, int))
{
    for (int i = 0; i < kWarmChanges * 2; ++i)
    {
        change(f, i);
        f.Frame();
    }
    const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
    for (int i = 0; i < kMeasuredChanges; ++i)
    {
        change(f, i);
        f.Frame();
    }
    return probe.Count();
}

void Report(const char* pass, std::uint64_t allocations)
{
    std::cout << "[ MEASURED ] " << allocations << " allocations over " << kMeasuredChanges << " frames: " << pass
              << std::endl;
}

} // namespace

// THE POSITIVE CONTROL FOR EVERY ZERO IN THIS FILE. A new element needs a new Yoga node, which the
// layout library allocates inside Update. If the window cannot see that, it cannot see a per-pass
// vector of the library either. Only a lower bound: what a new element costs is not this contract.
TEST(UILayoutAllocationTests, AStructuralChangeIsCountedInsideTheLayoutLibrary)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    TreeFixture f;
    if (!f.Init())
        GTEST_SKIP() << "no Vulkan device";
    AllocationsPerChangedFrame(f, &NoChange);

    UIElement* added = AddBox(f.FirstRow, "cell");
    std::uint64_t allocations = 0;
    {
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        f.Frame();
        allocations = probe.Count();
    }
    ASSERT_GT(added->GetLayoutWidth(), 0.0f) << "control: the new cell must be laid out inside the window";
    EXPECT_GT(allocations, 0u) << "POSITIVE CONTROL FAILED: a frame that creates a Yoga node counted no "
                                  "allocation, so this window cannot see the layout library and every zero "
                                  "in this file is void";
}

TEST(UILayoutAllocationTests, AWarmFrameWithNothingDirtyAllocatesNothing)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    TreeFixture f;
    if (!f.Init())
        GTEST_SKIP() << "no Vulkan device";
    ASSERT_GE(f.ElementCount, 300) << "control: the tree must be the representative size";

    const std::uint64_t allocations = AllocationsPerChangedFrame(f, &NoChange);
    Report("nothing dirty", allocations);
    EXPECT_EQ(allocations, 0u) << "a warm frame with nothing dirty allocated " << allocations << " times";
}

TEST(UILayoutAllocationTests, AWarmRelayoutOfOneResizedElementAllocatesNothing)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    TreeFixture f;
    if (!f.Init())
        GTEST_SKIP() << "no Vulkan device";

    const std::uint64_t allocations = AllocationsPerChangedFrame(f, &ResizeBar);
    // The last measured change (i = 7) set the 60 px width, so the relayout really ran.
    ASSERT_NEAR(f.ResizedBar->GetLayoutWidth(), 60.0f, kTolerancePx) << "control: the bar must take its new width";
    Report("one resized element", allocations);
    EXPECT_EQ(allocations, 0u) << "a warm relayout after one element changed its width allocated " << allocations
                               << " times over " << kMeasuredChanges << " frames";
}

TEST(UILayoutAllocationTests, AWarmRelayoutThatMeasuresTextAgainAllocatesNothing)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    TreeFixture f;
    if (!f.Init())
        GTEST_SKIP() << "no Vulkan device";

    RetextCaption(f, 0);
    f.Frame();
    const float shortWidth = f.RetextedCaption->GetLayoutWidth();
    const std::uint64_t allocations = AllocationsPerChangedFrame(f, &RetextCaption);
    ASSERT_GT(f.RetextedCaption->GetLayoutWidth(), shortWidth + 1.0f)
        << "control: the longer text must be measured again and widen the caption";
    Report("one label measured again", allocations);
    EXPECT_EQ(allocations, 0u) << "a warm relayout that measured a label again allocated " << allocations
                               << " times over " << kMeasuredChanges << " frames";
}

TEST(UILayoutAllocationTests, AWarmRelayoutAfterAViewportResizeAllocatesNothing)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    TreeFixture f;
    if (!f.Init())
        GTEST_SKIP() << "no Vulkan device";

    const std::uint64_t allocations = AllocationsPerChangedFrame(f, &ResizeViewport);
    ASSERT_NEAR(f.FirstRow->GetLayoutWidth(), static_cast<float>(kNarrowViewport), kTolerancePx)
        << "control: the rows must follow the viewport";
    Report("viewport resize", allocations);
    EXPECT_EQ(allocations, 0u) << "a warm relayout of the whole tree after a viewport resize allocated "
                               << allocations << " times over " << kMeasuredChanges << " frames";
}
