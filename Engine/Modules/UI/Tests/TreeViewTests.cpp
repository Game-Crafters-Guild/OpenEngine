#include <gtest/gtest.h>

#include "UI/Controls/TreeView.h"
#include "UI/Interaction/DragDrop/DragDropManager.h"
#include "UI/Interaction/Payload.h"
#include "UI/Interaction/Selection.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/StyleProperties.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"
#include "Platform/SystemMetrics.h"

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;

namespace {

class TestTreeProvider : public TreeChangeTrackingProvider {
public:
    int GetRootCount() const override { return 1; }

    TreeId GetRootId(int index) const override {
        (void)index;
        return 1; // single root
    }

    int GetChildCount(TreeId parent) const override {
        if (parent == 1) return 2;      // children: 2, 3
        if (parent == 2) return 1;      // child: 4
        return 0;                       // leaves
    }

    TreeId GetChildId(TreeId parent, int index) const override {
        if (parent == 1) {
            return (index == 0) ? 2 : 3;
        }
        if (parent == 2) {
            return 4;
        }
        return 0;
    }

    const char* GetLabel(TreeId id) const override {
        switch (id) {
        case 1: return "root";
        case 2: return "child-a";
        case 3: return "child-b";
        case 4: return "grandchild";
        default: return "";
        }
    }

    bool IsExpandable(TreeId id) const override {
        // Only nodes with children are expandable
        return id == 1 || id == 2;
    }
};

// One root with many leaves: a tree taller than its view.
class LongTreeProvider : public TreeChangeTrackingProvider {
public:
    static constexpr int kLeafCount = 60;

    int GetRootCount() const override { return 1; }
    TreeId GetRootId(int) const override { return 1; }
    int GetChildCount(TreeId parent) const override { return parent == 1 ? kLeafCount : 0; }
    TreeId GetChildId(TreeId, int index) const override { return static_cast<TreeId>(index + 2); }
    const char* GetLabel(TreeId id) const override { return id == 1 ? "root" : "leaf"; }
    bool IsExpandable(TreeId id) const override { return id == 1; }
};

// A tree under a manager on the shared headless device, laid out and drawn for a few frames.
struct TreeFixture
{
    // First member: destroyed last, once the fixture's UIManager has released its buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    Rendering::IDevice* Device = nullptr;
    std::unique_ptr<UiRgHarness> Rg;
    std::unique_ptr<UIManager> Ui;
    TreeView* Tree = nullptr;

    bool Build(ITreeDataProvider& provider, float width, float height)
    {
        Device = SharedHeadlessDevice();
        if (!Device)
            return false;
        Rg = std::make_unique<UiRgHarness>(Device);
        auto root = std::make_unique<UIElement>();
        auto tree = std::make_unique<TreeView>();
        Tree = tree.get();
        Tree->SetDataProvider(&provider);
        Tree->SetShowRoot(true);
        Tree->SetExpanded(1, true);
        Tree->Style().Set(Style::Width, StyleLength::Px(width)).Set(Style::Height, StyleLength::Px(height));
        root->AddChild(std::move(tree));
        Ui = std::make_unique<UIManager>(Device);
        Ui->SetLayoutSizeOverride(400, 400);
        Ui->SetRoot(std::move(root));
        Tree->RefreshFromProvider();
        Frames(3);
        return true;
    }

    void Frames(int count)
    {
        for (int i = 0; i < count; ++i)
        {
            Ui->Update(1.0f / 60.0f, /*interactive=*/true);
            DriveUiRender(*Ui, *Rg);
        }
    }

    // Lays each row out as the editor theme does: the foldout, a host's icon, then the title, side by
    // side. Without it the title sits under the foldout, at the foldout's left edge.
    bool UseRowLayout()
    {
        constexpr const char* kRowLayout = ".tree-item { display: flex; flex-direction: row; }"
                                           ".tree-foldout { order: 0; }"
                                           ".test-row-icon { order: 1; width: 12px; height: 12px; }"
                                           ".tree-title { order: 2; }";
        Stylesheet sheet{};
        if (!UIParsing::CSSParser::ParseStylesFromString(kRowLayout, sheet))
            return false;
        Ui->AddStylesheet(std::make_shared<const Stylesheet>(sheet));
        Frames(2);
        return true;
    }
};

// The drop hit of a pointer 1 px inside the top edge (`before`) or the bottom edge of `row`.
UI::Interaction::DropHit DropHitAtRowEdge(const TreeFixture& fixture, const UIElement& row, bool before)
{
    constexpr float kIntoTheEdgePx = 1.0f;
    const float y = before ? row.GetLayoutY() + kIntoTheEdgePx : row.GetLayoutY() + row.GetLayoutHeight() - kIntoTheEdgePx;
    UI::Interaction::DropHit hit{};
    EXPECT_TRUE(fixture.Tree->HitTestDropTarget(row.GetLayoutX() + 40.0f, y, hit));
    return hit;
}

// Shows the preview of `hit`, as the drag manager does, and gives back the line the tree draws for it
// (null when none).
const UIElement* ShowDropPreview(TreeFixture& fixture, const UI::Interaction::DropHit& hit, bool allowed)
{
    fixture.Tree->SetDropPreview({true, allowed, hit, {}});
    fixture.Frames(2);
    return fixture.Ui->GetRootElement()->FindById("tree-drop-indicator"_sid);
}

// Shows the preview of a drop at the top edge (`before`) or the bottom edge of `row`, as the drag
// manager does for a pointer there, and gives back the line the tree draws for it (null when none).
const UIElement* ShowDropAtRowEdge(TreeFixture& fixture, const UIElement& row, bool before, bool allowed)
{
    const UI::Interaction::DropHit hit = DropHitAtRowEdge(fixture, row, before);
    EXPECT_EQ(hit.Location,
              before ? UI::Interaction::DropLocation::BeforeItem : UI::Interaction::DropLocation::AfterItem);
    return ShowDropPreview(fixture, hit, allowed);
}

bool IsShown(const UIElement& element)
{
    return element.GetResolvedStyle().Layout.DisplayMode != DisplayMode::None;
}

constexpr const char* kRowIconClass = "test-row-icon";

// Gives a bound row an icon of its own after the foldout, as a host that draws its own icon does.
void AddRowIcon(TreeId, UIElement* row)
{
    for (const auto& child : row->GetChildren())
    {
        if (child && child->HasClass(kRowIconClass))
            return;
    }
    auto icon = std::make_unique<UIElement>();
    icon->AddClass(kRowIconClass);
    row->AddChild(std::move(icon));
}

const UIElement* RowIcon(const UIElement& row)
{
    for (const auto& child : row.GetChildren())
    {
        if (child && child->HasClass(kRowIconClass))
            return child.get();
    }
    return nullptr;
}

constexpr std::chrono::duration<float> kFrameAt60Hz{1.0f / 60.0f};
constexpr int kFramesInOneSecondAt60Hz = 60;

// A point at the middle of the tree's width, `fraction` of the way down its view.
Mathematics::Vector2 ViewPoint(const TreeView& tree, float fraction)
{
    return {tree.GetLayoutX() + tree.GetLayoutWidth() * 0.5f,
            tree.GetViewportLayoutY() + tree.GetViewportHeight() * fraction};
}

Mathematics::Vector2 PointAboveViewBottom(const TreeView& tree, float distance)
{
    return {ViewPoint(tree, 0.0f).x, tree.GetViewportLayoutY() + tree.GetViewportHeight() - distance};
}

// Holds a drag at `pointer` for a new hold of `frames` frames of `frame` each, as the drag manager steps
// it, and gives back how far the rows scrolled (positive: down).
float ScrollOfAHeldDrag(TreeView& tree, Mathematics::Vector2 pointer, std::chrono::duration<float> frame, int frames)
{
    const float before = tree.GetScrollOffsetY();
    tree.AutoScrollDuringDrag(pointer, std::chrono::duration<float>::zero());
    for (int i = 0; i < frames; ++i)
        tree.AutoScrollDuringDrag(pointer, frame);
    return tree.GetScrollOffsetY() - before;
}

} // namespace

TEST(TreeViewTests, ExpandAllExpandsAllExpandableNodes)
{
    TestTreeProvider provider;
    TreeView view;
    view.SetDataProvider(&provider);
    view.SetShowRoot(true);

    // Initially nothing is expanded
    EXPECT_FALSE(view.IsExpanded(1));
    EXPECT_FALSE(view.IsExpanded(2));
    EXPECT_FALSE(view.IsExpanded(3));
    EXPECT_FALSE(view.IsExpanded(4));

    view.ExpandAll();

    // All expandable nodes (those with children) should now be expanded
    EXPECT_TRUE(view.IsExpanded(1));
    EXPECT_TRUE(view.IsExpanded(2));

    // Leaf nodes should remain non-expandable/non-expanded
    EXPECT_FALSE(view.IsExpanded(3));
    EXPECT_FALSE(view.IsExpanded(4));
}

// The Hierarchy and the Assets folder tree rename with the file-manager gesture. Their trees drag
// rows, so the press captures the mouse and the release reaches the tree, not the row. A slow
// second click on the sole selected row sends the selection, then asks for a rename; the click
// that selects the row does not ask for a rename.
TEST(TreeViewTests, ASlowSecondClickOnTheSoleSelectionRequestsRename)
{
    SharedDeviceReleaseRetirement releaseRetirement;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No device";
    UiRgHarness harness(device);

    TestTreeProvider provider;
    UI::Interaction::SelectionModel selection;
    auto root = std::make_unique<UIElement>();
    auto owner = std::make_unique<TreeView>();
    TreeView* tree = owner.get();
    tree->SetDataProvider(&provider);
    tree->SetShowRoot(true);
    tree->SetSelectionModel(&selection);
    tree->SetSelectOnMouseUp(true);
    tree->SetDragPayloadBuilder([](TreeId) { return UI::Interaction::DragPayload{}; });
    tree->Style().Set(Style::Width, StyleLength::Px(240.0f)).Set(Style::Height, StyleLength::Px(200.0f));
    // The callbacks in the order they run: 'S' for a selection sent, 'R' for a rename request.
    std::string calls;
    std::vector<TreeId> renameRequests;
    tree->SetOnItemRenameRequested([&](TreeId id) { renameRequests.push_back(id); calls += 'R'; });
    tree->SetOnSelectionChanged([&](TreeId) { calls += 'S'; });
    root->AddChild(std::move(owner));
    UIManager ui(device);
    ui.SetLayoutSizeOverride(300, 300);
    ui.SetRoot(std::move(root));
    tree->RefreshFromProvider();
    auto frame = [&]()
    {
        ui.Update(1.0f / 60.0f, /*interactive=*/true);
        DriveUiRender(ui, harness);
    };
    for (int i = 0; i < 3; ++i)
        frame();

    const UIElement* row = tree->FindBoundRow(1);
    ASSERT_NE(row, nullptr) << "the root row is not bound";
    const float x = row->GetLayoutX() + row->GetLayoutWidth() * 0.5f;
    const float y = row->GetLayoutY() + row->GetLayoutHeight() * 0.5f;
    auto click = [&]()
    {
        ui.OnMouseMove(x, y);
        frame();
        ui.OnMouseButton(0, true);
        frame();
        ui.OnMouseButton(0, false);
        frame();
        frame();
    };

    click();
    ASSERT_TRUE(selection.IsSelected(1)) << "the first click did not select the row; the test is vacuous";
    EXPECT_TRUE(renameRequests.empty()) << "the selecting click is not a rename request";
    calls.clear();

    std::this_thread::sleep_for(Platform::GetDoubleClickInterval() + std::chrono::milliseconds(50));
    click();
    EXPECT_EQ(renameRequests, std::vector<TreeId>{1});
    // A host showing another item (the Inspector on an asset) returns to this one on the click.
    EXPECT_EQ(calls, "SR") << "the rename click must send the selection, then request the rename";
}

// A drop on a row outside the view needs the rows to scroll during the drag: a drag held near an
// edge of the tree scrolls toward that edge, and a drag in the middle leaves it still.
TEST(TreeViewTests, ADragHeldNearAnEdgeScrollsTheRowsTowardIt)
{
    LongTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 120.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    ASSERT_GT(tree.GetContentHeight(), tree.GetViewportHeight()) << "the rows fit the view; the test is vacuous";

    EXPECT_EQ(ScrollOfAHeldDrag(tree, ViewPoint(tree, 0.5f), kFrameAt60Hz, kFramesInOneSecondAt60Hz), 0.0f)
        << "a drag in the middle of the rows scrolled them";
    EXPECT_GT(ScrollOfAHeldDrag(tree, PointAboveViewBottom(tree, 4.0f), kFrameAt60Hz, kFramesInOneSecondAt60Hz), 0.0f)
        << "a drag at the bottom edge did not scroll the rows";
    const Mathematics::Vector2 nearTop{ViewPoint(tree, 0.0f).x, tree.GetViewportLayoutY() + 4.0f};
    EXPECT_LT(ScrollOfAHeldDrag(tree, nearTop, kFrameAt60Hz, kFramesInOneSecondAt60Hz), 0.0f)
        << "a drag at the top edge did not scroll the rows up";
}

// A drag that only crosses an edge band on its way to a row leaves the rows where they are: the scroll
// starts once the pointer has stayed in the band for a moment, and a pointer that leaves the band
// starts that wait again.
TEST(TreeViewTests, ADragScrollsOnlyAfterItStaysInTheEdgeBand)
{
    LongTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 120.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    const Mathematics::Vector2 nearBottom = PointAboveViewBottom(tree, 4.0f);
    const std::chrono::duration<float> step = kFrameAt60Hz;

    UI::Interaction::DragDropManager* drag = fixture.Ui->GetDragDropManager();
    ASSERT_NE(drag, nullptr);
    tree.SetAcceptsPayload([](UI::Interaction::PayloadTypeId) { return true; });
    drag->BeginDrag(UI::Interaction::DragPayload::Create(1));
    drag->UpdateHover(&tree, nearBottom.x, nearBottom.y);
    drag->UpdateHover(&tree, nearBottom.x, nearBottom.y);
    drag->CancelDrag();
    EXPECT_EQ(tree.GetScrollOffsetY(), 0.0f) << "a drag that enters the band scrolls at once";

    constexpr int kFramesInsideTheDwell = 18; // 0.3 s at 60 Hz
    EXPECT_EQ(ScrollOfAHeldDrag(tree, nearBottom, step, kFramesInsideTheDwell), 0.0f)
        << "the rows scrolled before the dwell";
    tree.AutoScrollDuringDrag(nearBottom, step * static_cast<float>(kFramesInsideTheDwell));
    EXPECT_GT(tree.GetScrollOffsetY(), 0.0f) << "a drag held past the dwell did not scroll";

    const float scrolled = tree.GetScrollOffsetY();
    tree.AutoScrollDuringDrag(ViewPoint(tree, 0.5f), step);
    for (int i = 0; i < kFramesInsideTheDwell; ++i)
        tree.AutoScrollDuringDrag(nearBottom, step);
    EXPECT_EQ(tree.GetScrollOffsetY(), scrolled) << "a pointer back in the band skipped the dwell";
}

// The edge scroll moves at a speed in pixels per second: a drag held for the same time scrolls the
// same distance whatever the frame rate.
TEST(TreeViewTests, AHeldDragScrollsTheSameDistanceAtTwoFrameRates)
{
    LongTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 120.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    const Mathematics::Vector2 nearBottom = PointAboveViewBottom(tree, 4.0f);

    // A hold of 0.75 s: long enough to pass the dwell, short enough that both holds stay inside the rows.
    constexpr int kFramesInTheHoldAt60Hz = 45;
    constexpr int kFramesInTheHoldAt144Hz = 108;
    const float at60Hz = ScrollOfAHeldDrag(tree, nearBottom, kFrameAt60Hz, kFramesInTheHoldAt60Hz);
    const float at144Hz = ScrollOfAHeldDrag(tree, nearBottom, std::chrono::duration<float>(1.0f / 144.0f),
                                            kFramesInTheHoldAt144Hz);
    ASSERT_GT(at60Hz, 0.0f) << "the held drag did not scroll; the test is vacuous";
    EXPECT_NEAR(at144Hz, at60Hz, 0.5f) << "the scroll distance follows the frame rate";
    EXPECT_LT(tree.GetScrollOffsetY(), tree.GetContentHeight() - tree.GetViewportHeight())
        << "the rows reached their end, so the second distance is cut";
}

// One stalled frame of a held drag does not throw the rows: a step scrolls at most 0.1 s at the top speed.
TEST(TreeViewTests, AStalledFrameOfAHeldDragScrollsAtMostOneShortStep)
{
    LongTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 120.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    const Mathematics::Vector2 nearBottom = PointAboveViewBottom(tree, 4.0f);
    constexpr int kFramesPastTheDwell = 30; // 0.5 s at 60 Hz
    constexpr std::chrono::duration<float> kStalledFrame{1.0f};
    constexpr float kMostScrollOfOneStepPx = 600.0f * 0.1f; // the top speed for the longest step

    ASSERT_GT(ScrollOfAHeldDrag(tree, nearBottom, kFrameAt60Hz, kFramesPastTheDwell), 0.0f)
        << "the held drag did not scroll; the test is vacuous";
    const float before = tree.GetScrollOffsetY();
    tree.AutoScrollDuringDrag(nearBottom, kStalledFrame);
    EXPECT_GT(tree.GetScrollOffsetY(), before) << "the scroll stopped at the stalled frame";
    EXPECT_LE(tree.GetScrollOffsetY() - before, kMostScrollOfOneStepPx + 0.5f) << "a stalled frame threw the rows";
}

// The scroll starts slowly after the dwell, so the row at the edge stays under the pointer for a moment
// and a user who rests on it to read its mark can still drop on it.
TEST(TreeViewTests, AHeldDragStartsToScrollSlowlyAfterTheDwell)
{
    LongTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 120.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    const Mathematics::Vector2 nearBottom = PointAboveViewBottom(tree, 4.0f);
    constexpr int kFramesToOneTenthPastTheDwell = 27; // 0.45 s at 60 Hz; the dwell is 0.35 s
    constexpr float kHalfOfTheTopSpeedForOneTenthPx = 600.0f * 0.1f * 0.5f;

    const float scrolled = ScrollOfAHeldDrag(tree, nearBottom, kFrameAt60Hz, kFramesToOneTenthPastTheDwell);
    EXPECT_GT(scrolled, 0.0f) << "the rows did not scroll after the dwell";
    EXPECT_LT(scrolled, kHalfOfTheTopSpeedForOneTenthPx) << "the scroll starts at full speed and moves the row away";
}

// The line of a drop before a row shows the depth where the dragged item lands: it starts under the
// icons of the rows at that depth, and a refused drop marks it. A tree with no style sheet of its own
// draws it: the UI module's default sheet gives it its thickness and color.
TEST(TreeViewTests, ABeforeLineStartsAtTheDepthWhereTheDropLands)
{
    TestTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 200.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    tree.SetOnRowBound(&AddRowIcon);
    tree.SetExpanded(2, true);
    tree.RefreshFromProvider();
    ASSERT_TRUE(fixture.UseRowLayout());

    const UIElement* rootRow = tree.FindBoundRow(1);
    const UIElement* deepRow = tree.FindBoundRow(4);
    ASSERT_NE(rootRow, nullptr);
    ASSERT_NE(deepRow, nullptr) << "the grandchild row is not bound";
    ASSERT_NE(tree.FindBoundRowTitle(4), nullptr);
    const UIElement* deepIcon = RowIcon(*deepRow);
    ASSERT_NE(deepIcon, nullptr) << "the row took no icon";
    ASSERT_GT(deepIcon->GetLayoutX(), deepRow->GetChildren().front()->GetLayoutX())
        << "the icon starts at the foldout; the test cannot tell the icon column from the foldout";
    ASSERT_LT(deepIcon->GetLayoutX(), tree.FindBoundRowTitle(4)->GetLayoutX())
        << "the icon is not before the title; the test cannot tell the icon column from the title";

    const UIElement* rootLine = ShowDropAtRowEdge(fixture, *rootRow, /*before=*/true, /*allowed=*/true);
    ASSERT_NE(rootLine, nullptr) << "no drop line";
    const float rootLeft = rootLine->GetLayoutX();
    EXPECT_GT(rootLine->GetLayoutHeight(), 0.0f) << "the line has no thickness without the editor theme";
    EXPECT_GT(rootLine->GetResolvedStyle().Visual.BackgroundColor >> 24, 0u) << "the line has no color without the editor theme";
    const UIElement* deepLine = ShowDropAtRowEdge(fixture, *deepRow, /*before=*/true, /*allowed=*/true);
    ASSERT_NE(deepLine, nullptr);
    EXPECT_NEAR(deepLine->GetLayoutX() - rootLeft, 2.0f * tree.GetChildIndent(), 0.5f)
        << "the line does not start at the landing depth";
    EXPECT_NEAR(deepLine->GetLayoutX(), deepIcon->GetLayoutX(), 0.5f)
        << "the line does not start under the icons of the rows at the landing depth";
    EXPECT_FALSE(deepLine->HasClass("tree-drop-indicator-refused"));

    const UIElement* refusedLine = ShowDropAtRowEdge(fixture, *deepRow, /*before=*/true, /*allowed=*/false);
    ASSERT_NE(refusedLine, nullptr);
    EXPECT_TRUE(refusedLine->HasClass("tree-drop-indicator-refused")) << "a refused drop does not mark its line";
}

// The bottom edge of an open row is the gap before its first child: the drop lands there, and its line
// is drawn at the pointer, under the icons of the children. A closed row keeps the gap after it.
TEST(TreeViewTests, TheBottomEdgeOfAnOpenRowIsTheGapBeforeItsFirstChild)
{
    TestTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 200.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    tree.SetExpanded(2, true);
    tree.RefreshFromProvider();
    fixture.Frames(3);
    ASSERT_TRUE(fixture.UseRowLayout());

    const UIElement* openRow = tree.FindBoundRow(2);
    const UIElement* firstChild = tree.FindBoundRow(4);
    const UIElement* closedRow = tree.FindBoundRow(3);
    ASSERT_NE(openRow, nullptr);
    ASSERT_NE(firstChild, nullptr) << "the open row shows no child";
    ASSERT_NE(closedRow, nullptr);
    ASSERT_NE(tree.FindBoundRowTitle(4), nullptr);

    const UI::Interaction::DropHit hit = DropHitAtRowEdge(fixture, *openRow, /*before=*/false);
    EXPECT_EQ(hit.Location, UI::Interaction::DropLocation::BeforeItem);
    EXPECT_EQ(hit.TargetId, 4u) << "the drop does not land before the first child";
    const UIElement* line = ShowDropPreview(fixture, hit, /*allowed=*/true);
    ASSERT_NE(line, nullptr) << "no drop line";
    EXPECT_NEAR(line->GetLayoutY(), openRow->GetLayoutY() + openRow->GetLayoutHeight(), 0.5f)
        << "the line is not at the bottom edge of the open row";
    EXPECT_NEAR(line->GetLayoutX(), tree.FindBoundRowTitle(4)->GetLayoutX(), 0.5f)
        << "the line is not at the depth of the children";

    const UI::Interaction::DropHit closedHit = DropHitAtRowEdge(fixture, *closedRow, /*before=*/false);
    EXPECT_EQ(closedHit.Location, UI::Interaction::DropLocation::AfterItem);
    EXPECT_EQ(closedHit.TargetId, 3u) << "the bottom edge of a row with no children is not the gap after it";
}

// A tree that takes no drop between rows, as a tree in name order: each edge of an open or a closed row
// is the row itself, no line is drawn, and the space under the rows is empty space.
TEST(TreeViewTests, WithoutDropsBetweenRowsTheWholeRowTakesTheDrop)
{
    TestTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 200.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    tree.SetDropsBetweenRows(false);
    tree.SetExpanded(2, true);
    tree.RefreshFromProvider();
    fixture.Frames(3);

    for (const TreeId id : {TreeId{2}, TreeId{3}})
    {
        const UIElement* row = tree.FindBoundRow(id);
        ASSERT_NE(row, nullptr);
        for (const bool before : {true, false})
        {
            const UI::Interaction::DropHit hit = DropHitAtRowEdge(fixture, *row, before);
            EXPECT_EQ(hit.Location, UI::Interaction::DropLocation::OnItem)
                << "row " << id << (before ? ", top edge" : ", bottom edge") << ": the drop does not land on the row";
            EXPECT_EQ(hit.TargetId, id);
        }
    }

    const UIElement* line = ShowDropPreview(fixture, DropHitAtRowEdge(fixture, *tree.FindBoundRow(3), false), true);
    EXPECT_TRUE(line == nullptr || !IsShown(*line)) << "a line is drawn between rows";

    UI::Interaction::DropHit under{};
    ASSERT_TRUE(tree.HitTestDropTarget(tree.GetLayoutX() + 40.0f, tree.GetLayoutY() + tree.GetLayoutHeight() - 2.0f, under));
    EXPECT_EQ(under.Location, UI::Interaction::DropLocation::OnEmptySpace) << "the space under the rows lands beside the last row";
}

// An open row with more children than the view holds still shows the line of a drop at its bottom edge.
TEST(TreeViewTests, TheLineUnderAnOpenRowWithManyChildrenIsInTheView)
{
    LongTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 120.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    const UIElement* root = tree.FindBoundRow(1);
    ASSERT_NE(root, nullptr);
    ASSERT_GT(tree.GetContentHeight(), tree.GetViewportHeight()) << "the children fit the view; the test is vacuous";

    const UIElement* line = ShowDropPreview(fixture, DropHitAtRowEdge(fixture, *root, /*before=*/false), true);
    ASSERT_NE(line, nullptr) << "no drop line";
    EXPECT_TRUE(IsShown(*line)) << "the line of a drop under the open row is hidden";
    EXPECT_NEAR(line->GetLayoutY(), root->GetLayoutY() + root->GetLayoutHeight(), 0.5f)
        << "the line is not at the pointer";
}

// The line ends at the right edge of the rows: it does not run over the scrollbar beside them.
TEST(TreeViewTests, TheDropLineEndsAtTheRightEdgeOfTheRows)
{
    LongTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 120.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    const UIElement* row = tree.FindBoundRow(3);
    ASSERT_NE(row, nullptr);
    ASSERT_LT(tree.GetViewportWidth(), tree.GetLayoutWidth() - 0.5f) << "no scrollbar beside the rows; the test is vacuous";

    const UIElement* line = ShowDropAtRowEdge(fixture, *row, /*before=*/true, /*allowed=*/true);
    ASSERT_NE(line, nullptr) << "no drop line";
    EXPECT_LE(line->GetLayoutX() + line->GetLayoutWidth(), row->GetLayoutX() + tree.GetViewportWidth() + 0.5f)
        << "the line runs past the rows";
}

// During a drag the user sees which rows move apart from the row where they land: the source row and
// the rows under it carry the moving class from the start of the drag until its release.
TEST(TreeViewTests, TheRowThatADragMovesIsMarkedUntilTheRelease)
{
    TestTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 200.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    tree.SetDragPayloadBuilder([](TreeId id) { return UI::Interaction::DragPayload::Create(id); });
    tree.SetExpanded(2, true);
    tree.RefreshFromProvider();
    fixture.Frames(3);

    const UIElement* source = tree.FindBoundRow(2);
    ASSERT_NE(source, nullptr);
    const float x = source->GetLayoutX() + source->GetLayoutWidth() * 0.5f;
    const float y = source->GetLayoutY() + source->GetLayoutHeight() * 0.5f;
    UIManager& ui = *fixture.Ui;
    ui.OnMouseMove(x, y);
    fixture.Frames(1);
    ui.OnMouseButton(0, true);
    fixture.Frames(1);
    EXPECT_FALSE(tree.FindBoundRow(2)->HasClass("tree-item-moving")) << "a press alone is not a drag";

    ui.OnMouseMove(x, y - 30.0f);
    fixture.Frames(2);
    ASSERT_TRUE(ui.GetDragDropManager()->IsDragging()) << "the move did not start a drag; the test is vacuous";
    EXPECT_TRUE(tree.FindBoundRow(2)->HasClass("tree-item-moving")) << "the dragged row is not marked";
    EXPECT_TRUE(tree.FindBoundRow(4)->HasClass("tree-item-moving")) << "the row under the dragged row is not marked";
    EXPECT_GT(tree.FindBoundRow(4)->GetResolvedStyle().Visual.BackgroundColor >> 24, 0u)
        << "a moving row has no plate, so it looks like a disabled row";
    EXPECT_FALSE(tree.FindBoundRow(1)->HasClass("tree-item-moving")) << "a row that does not move is marked";
    EXPECT_FALSE(tree.FindBoundRow(3)->HasClass("tree-item-moving")) << "a sibling that does not move is marked";

    ui.OnMouseButton(0, false);
    fixture.Frames(2);
    EXPECT_FALSE(tree.FindBoundRow(2)->HasClass("tree-item-moving")) << "the mark outlives the drag";
    EXPECT_FALSE(tree.FindBoundRow(4)->HasClass("tree-item-moving")) << "the mark outlives the drag";
}

// A drop onto a row under the dragged row is refused, and that row shows its mark at full strength:
// it is not dimmed with the other rows that move.
TEST(TreeViewTests, TheRowADropLandsOnIsNotDimmedWithTheRowsThatMove)
{
    TestTreeProvider provider;
    TreeFixture fixture;
    if (!fixture.Build(provider, 240.0f, 200.0f))
        GTEST_SKIP() << "No device";
    TreeView& tree = *fixture.Tree;
    tree.SetDragPayloadBuilder([](TreeId id) { return UI::Interaction::DragPayload::Create(id); });
    tree.SetAcceptsPayload([](UI::Interaction::PayloadTypeId) { return true; });
    tree.SetOnCanDrop([](const UI::Interaction::DropRequest&) { return UI::Interaction::DropFeedback{false, "Refused"}; });
    tree.SetExpanded(2, true);
    tree.RefreshFromProvider();
    fixture.Frames(3);

    const UIElement* source = tree.FindBoundRow(2);
    const UIElement* child = tree.FindBoundRow(4);
    ASSERT_NE(source, nullptr);
    ASSERT_NE(child, nullptr);
    const float x = source->GetLayoutX() + source->GetLayoutWidth() * 0.5f;
    UIManager& ui = *fixture.Ui;
    ui.OnMouseMove(x, source->GetLayoutY() + source->GetLayoutHeight() * 0.5f);
    fixture.Frames(1);
    ui.OnMouseButton(0, true);
    fixture.Frames(1);
    const float childMiddleY = child->GetLayoutY() + child->GetLayoutHeight() * 0.5f;
    ui.OnMouseMove(x, childMiddleY);
    fixture.Frames(1);
    ui.OnMouseMove(x + 1.0f, childMiddleY);
    fixture.Frames(2);
    ASSERT_TRUE(ui.GetDragDropManager()->IsDragging()) << "the move did not start a drag; the test is vacuous";

    const UIElement* target = tree.FindBoundRow(4);
    EXPECT_TRUE(target->HasClass("drop-onto-invalid")) << "the row under the pointer does not show the refusal";
    EXPECT_FALSE(target->HasClass("tree-item-moving")) << "the row a drop lands on is dimmed with the moving rows";
    EXPECT_FLOAT_EQ(target->GetResolvedStyle().Visual.Opacity, 1.0f) << "the mark of the refused row is dimmed";
    EXPECT_TRUE(tree.FindBoundRow(2)->HasClass("tree-item-moving")) << "the dragged row lost its moving mark";

    ui.OnMouseButton(0, false);
    fixture.Frames(2);
}
