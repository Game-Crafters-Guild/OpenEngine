// A press that ends as a cancel ends the control's gesture, keeps nothing of the drag, and a later
// move with the button up does not continue it. The holder is disabled while the press is held,
// so the manager ends the release as a cancel (UIManager::DispatchMouseButtonRelease).

#include <gtest/gtest.h>

#include "UI/Controls/DockTab.h"
#include "UI/Controls/DockspaceElement.h"
#include "UI/Controls/GridView.h"
#include "UI/Controls/ListView.h"
#include "UI/Controls/Splitter.h"
#include "UI/Controls/TableView.h"
#include "UI/Controls/TreeView.h"
#include "UI/Controls/WeightedPane.h"
#include "UI/Interaction/DragDrop/DragDropManager.h"
#include "UI/Interaction/Payload.h"
#include "UI/Interaction/Selection.h"
#include "UI/Layout/Docking.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/StyleProperties.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr float kFrameSeconds = 1.0f / 60.0f;
constexpr int kSettleFrames = 3;

// A real UIManager over a headless device: presses, moves and releases go through the pointer
// router and its hit test against the last completed layout.
struct PointerHarness
{
    // First member: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    std::unique_ptr<UiRgHarness> Rg;
    std::unique_ptr<UIManager> Ui;

    // False only without a Vulkan device; a stylesheet that does not parse fails the test.
    bool Build(std::unique_ptr<UIElement> root, const char* css = nullptr)
    {
        Rendering::IDevice* device = SharedHeadlessDevice();
        if (!device)
            return false;
        UIRegistration::RegisterBuiltInControls();
        Rg = std::make_unique<UiRgHarness>(device);
        Ui = std::make_unique<UIManager>(device);
        Ui->SetLayoutSizeOverride(400, 300);
        Ui->SetRoot(std::move(root));
        if (css)
        {
            Stylesheet sheet{};
            EXPECT_TRUE(UIParsing::CSSParser::ParseStylesFromString(css, sheet));
            Ui->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
        }
        Settle();
        return true;
    }
    void Frame()
    {
        Ui->Update(kFrameSeconds, /*interactive=*/true);
        DriveUiRender(*Ui, *Rg);
    }
    void Settle()
    {
        for (int i = 0; i < kSettleFrames; ++i)
            Frame();
    }
    void MoveTo(float x, float y)
    {
        Ui->OnMouseMove(x, y);
        Frame();
    }
    void Press(bool down)
    {
        Ui->OnMouseButton(0, down);
        Frame();
    }
    // Ends the held press as a cancel, then enables `holder` again so later moves reach it.
    void CancelHeldPress(UIElement& holder)
    {
        ASSERT_TRUE(Ui->IsMouseCaptured()) << "no press is held; the cancel would test nothing";
        holder.SetEnabled(false);
        Frame();
        Press(false);
        ASSERT_FALSE(Ui->IsMouseCaptured()) << "the release did not end the press";
        holder.SetEnabled(true);
        Frame();
    }
    bool IsDragDropActive() const { return Ui->GetDragDropManager()->IsDragging(); }
};

float CenterX(const UIElement& el)
{
    return el.GetLayoutX() + el.GetLayoutWidth() * 0.5f;
}

float CenterY(const UIElement& el)
{
    return el.GetLayoutY() + el.GetLayoutHeight() * 0.5f;
}

// Three leaves side by side: tabs A and B on the left, then tab C, then tab D. The splitter under
// test sits between C and D: the root split's own splitter has no path in the dock model.
constexpr const char* kDockCss = R"(
#dock { display: flex; width: 400px; height: 300px; }
.dock-split { display: flex; flex-direction: row; flex-grow: 1; }
.pane { display: flex; flex-direction: column; }
.splitter { width: 4px; }
.dock-leaf { display: flex; flex-direction: column; flex-grow: 1; }
.tabbar { display: flex; flex-direction: row; height: 24px; }
.tab { width: 80px; height: 24px; }
.dock-content { flex-grow: 1; }
)";

class DockFixture
{
  public:
    bool Build()
    {
        m_Model.RegisterPanel("A", &m_PanelA);
        m_Model.RegisterPanel("B", &m_PanelB);
        m_Model.RegisterPanel("C", &m_PanelC);
        m_Model.RegisterPanel("D", &m_PanelD);
        auto split = DockNode::MakeSplit(DockPosition::Left, 0.5f);
        split->First()->AddTab("A");
        split->First()->AddTab("B");
        split->Second()->SetSplit(DockPosition::Left, 0.5f, DockNode::MakeLeaf(), DockNode::MakeLeaf());
        split->Second()->First()->AddTab("C");
        split->Second()->Second()->AddTab("D");
        m_Model.SetRoot(std::move(split));

        auto dock = std::make_unique<DockspaceElement>();
        dock->SetId("dock");
        Dock = dock.get();
        Dock->BindModel(&m_Model);
        Dock->RebuildFromModel();
        auto root = std::make_unique<UIElement>();
        root->AddChild(std::move(dock));
        if (!H.Build(std::move(root), kDockCss))
            return false;
        Split = dynamic_cast<Splitter*>(Dock->FindById(HashStringId("split:1")));
        TabA = dynamic_cast<DockTab*>(Dock->FindById(HashStringId("tab:A")));
        TabB = dynamic_cast<DockTab*>(Dock->FindById(HashStringId("tab:B")));
        TabC = dynamic_cast<DockTab*>(Dock->FindById(HashStringId("tab:C")));
        return true;
    }

    const WeightedPane* FirstPane() const
    {
        return dynamic_cast<const WeightedPane*>(Split->GetParent()->GetChildren()[0].get());
    }
    const WeightedPane* SecondPane() const
    {
        return dynamic_cast<const WeightedPane*>(Split->GetParent()->GetChildren()[2].get());
    }
    float ViewRatio() const
    {
        const float a = FirstPane()->GetFlexWeight();
        return a / (a + SecondPane()->GetFlexWeight());
    }
    float ModelRatio() const { return m_Model.GetRoot()->Second()->GetSplitRatio(); }
    const std::vector<std::string>& LeftTabs() const { return m_Model.GetRoot()->First()->GetTabs(); }

    PointerHarness H;
    DockspaceElement* Dock = nullptr;
    Splitter* Split = nullptr;
    DockTab* TabA = nullptr;
    DockTab* TabB = nullptr;
    DockTab* TabC = nullptr;

  private:
    UIElement m_PanelA{"panel-a"};
    UIElement m_PanelB{"panel-b"};
    UIElement m_PanelC{"panel-c"};
    UIElement m_PanelD{"panel-d"};
    DockingManager m_Model;
};

class UniformRows : public ListChangeTrackingProvider
{
  public:
    int GetItemCount() const override { return 10; }
    ListId GetItemId(int index) const override { return static_cast<ListId>(index + 1); }
    float GetItemHeight(int /*index*/) const override { return 24.0f; }
};

class UniformCells : public GridChangeTrackingProvider
{
  public:
    int GetItemCount() const override { return 12; }
    GridId GetItemId(int index) const override { return static_cast<GridId>(index + 1); }
    const char* GetLabel(GridId /*id*/) const override { return "item"; }
    uint64_t GetIcon(GridId /*id*/) const override { return 0; }
    const char* GetTypeKey(GridId /*id*/) const override { return ""; }
    void ApplySort(const SortDescriptor& /*desc*/) override {}
    void ApplyGrouping(const GroupDescriptor& /*desc*/) override {}
};

// A root with three children, all shown.
class ThreeRowTree : public TreeChangeTrackingProvider
{
  public:
    int GetRootCount() const override { return 1; }
    TreeId GetRootId(int /*index*/) const override { return 1; }
    int GetChildCount(TreeId parent) const override { return parent == 1 ? 3 : 0; }
    TreeId GetChildId(TreeId /*parent*/, int index) const override { return static_cast<TreeId>(index + 2); }
    const char* GetLabel(TreeId /*id*/) const override { return "row"; }
    bool IsExpandable(TreeId id) const override { return id == 1; }
};

UI::Interaction::DragPayload MakeRowPayload()
{
    return UI::Interaction::DragPayload::Create(1);
}

constexpr const char* kTreeCss = R"(
.tree-item { display: flex; flex-direction: row; }
.tree-row-lock { width: 16px; height: 16px; }
)";

struct TreeFixture
{
    // `configure` sets the tree's callbacks before its rows are built: a row takes its lock icon
    // when it is created.
    bool Build(const std::function<void(TreeView&)>& configure)
    {
        auto view = std::make_unique<TreeView>();
        Tree = view.get();
        Tree->SetDataProvider(&Provider);
        Tree->SetShowRoot(true);
        Tree->SetExpanded(1, true);
        Tree->SetSelectionModel(&Selection);
        Tree->Style().Set(Style::Width, StyleLength::Px(240.0f)).Set(Style::Height, StyleLength::Px(200.0f));
        configure(*Tree);
        auto root = std::make_unique<UIElement>();
        root->AddChild(std::move(view));
        if (!H.Build(std::move(root), kTreeCss))
            return false;
        Tree->RefreshFromProvider();
        H.Settle();
        return true;
    }
    const UIElement* Row(TreeId id) const { return Tree->FindBoundRow(id); }
    const UIElement* Lock(TreeId id) const
    {
        const UIElement* row = Tree->FindBoundRow(id);
        for (const auto& child : row->GetChildren())
        {
            if (child->HasClass("tree-row-lock"))
                return child.get();
        }
        return nullptr;
    }

    PointerHarness H;
    ThreeRowTree Provider;
    UI::Interaction::SelectionModel Selection;
    TreeView* Tree = nullptr;
};

UIElement* FindWithClass(UIElement& element, const char* className)
{
    if (element.HasClass(className))
        return &element;
    for (const auto& child : element.GetChildren())
    {
        if (UIElement* found = FindWithClass(*child, className))
            return found;
    }
    return nullptr;
}

// The table's own sheet lives in the editor mount, which this suite does not stage.
constexpr const char* kTableCss = R"(
.table-view { display: flex; flex-direction: column; width: 400px; height: 200px; }
.table-view-body { flex-grow: 1; }
.axis-header { display: flex; flex-direction: row; height: 24px; }
.axis-header-cell { display: flex; flex-direction: row; height: 24px; }
.axis-header-title { flex-grow: 1; }
.axis-divider { width: 8px; height: 24px; }
.table-view-row { display: flex; flex-direction: row; height: 24px; }
)";

// Two 100 px columns and the fill track; the divider of the first column resizes it.
struct TableFixture
{
    bool Build()
    {
        auto view = std::make_unique<TableView>();
        Table = view.get();
        Table->SetColumns({MakeColumn("a"_sid), MakeColumn("b"_sid), TrackDef::MakeFill()});
        Table->SetRowProvider(&Provider);
        auto root = std::make_unique<UIElement>();
        root->AddChild(std::move(view));
        if (!H.Build(std::move(root), kTableCss))
            return false;
        Table->Refresh();
        H.Settle();
        Header = FindWithClass(*Table, "axis-header");
        Divider = FindWithClass(*Table, "axis-divider");
        return true;
    }
    static TrackDef MakeColumn(StringId key)
    {
        TrackDef track;
        track.Key = key;
        track.Size = 100.0f;
        return track;
    }
    float FirstColumnSize() const { return Table->Columns().Tracks()[0].Size; }
    // Every body row sizes its cells from the same columns, so the first cell found is in column 0.
    float FirstBodyCellWidth() const { return FindWithClass(*Table, "table-view-cell")->GetLayoutWidth(); }

    PointerHarness H;
    UniformRows Provider;
    TableView* Table = nullptr;
    UIElement* Header = nullptr;
    UIElement* Divider = nullptr;
};

} // namespace

TEST(CancelledPointerGestureTests, ACancelledSplitterDragPutsTheSplitBackAndALaterMoveDoesNotResize)
{
    DockFixture f;
    if (!f.Build())
        GTEST_SKIP() << "No device";
    ASSERT_NE(f.Split, nullptr);
    const float y = CenterY(*f.Split);
    f.H.MoveTo(CenterX(*f.Split), y);
    f.H.Press(true);
    f.H.MoveTo(CenterX(*f.Split) + 40.0f, y);
    ASSERT_GT(f.ViewRatio(), 0.55f) << "the press did not drag the split";

    f.H.CancelHeldPress(*f.Split);
    EXPECT_FLOAT_EQ(f.ViewRatio(), 0.5f) << "the cancelled drag left the panes at the dragged split";
    EXPECT_FLOAT_EQ(f.ModelRatio(), 0.5f) << "the cancelled drag wrote the dock model";

    f.H.MoveTo(CenterX(*f.Split), y);
    f.H.MoveTo(CenterX(*f.Split) + 30.0f, y);
    EXPECT_FLOAT_EQ(f.ViewRatio(), 0.5f) << "a move with the button up resized the split";
}

TEST(CancelledPointerGestureTests, AReleasedSplitterDragWritesTheSplitToTheDockModel)
{
    DockFixture f;
    if (!f.Build())
        GTEST_SKIP() << "No device";
    ASSERT_NE(f.Split, nullptr);
    const float y = CenterY(*f.Split);
    f.H.MoveTo(CenterX(*f.Split), y);
    f.H.Press(true);
    f.H.MoveTo(CenterX(*f.Split) + 40.0f, y);
    f.H.Press(false);

    EXPECT_GT(f.ModelRatio(), 0.55f) << "the release did not write the dragged split";
    EXPECT_FLOAT_EQ(f.ModelRatio(), f.ViewRatio());
}

TEST(CancelledPointerGestureTests, ACancelledTabDragEndsItsDragFeedbackAndALaterHoverDoesNotDragTheTab)
{
    DockFixture f;
    if (!f.Build())
        GTEST_SKIP() << "No device";
    ASSERT_NE(f.TabA, nullptr);
    const float x = CenterX(*f.TabA);
    const float y = CenterY(*f.TabA);
    f.H.MoveTo(x, y);
    f.H.Press(true);
    f.H.MoveTo(x, y + 100.0f);
    ASSERT_TRUE(f.TabA->HasClass("dragging")) << "the press did not drag the tab";

    f.H.CancelHeldPress(*f.TabA);
    EXPECT_FALSE(f.TabA->HasClass("dragging")) << "the cancelled drag kept its drag feedback";

    f.H.MoveTo(x, y);
    f.H.MoveTo(x + 20.0f, y);
    EXPECT_FALSE(f.TabA->HasClass("dragging")) << "a move with the button up dragged the tab";
    EXPECT_EQ(f.LeftTabs(), (std::vector<std::string>{"A", "B"}));
}

TEST(CancelledPointerGestureTests, ACancelledTabDragInItsOwnBarPutsTheTabOrderFromThePressBack)
{
    DockFixture f;
    if (!f.Build())
        GTEST_SKIP() << "No device";
    ASSERT_NE(f.TabA, nullptr);
    const float x = CenterX(*f.TabA);
    const float y = CenterY(*f.TabA);
    f.H.MoveTo(x, y);
    f.H.Press(true);
    f.H.MoveTo(x + 40.0f, y);
    f.H.MoveTo(x + 110.0f, y);
    ASSERT_EQ(f.LeftTabs(), (std::vector<std::string>{"B", "A"})) << "the drag did not reorder the tabs live";

    f.H.CancelHeldPress(*f.TabA);
    EXPECT_EQ(f.LeftTabs(), (std::vector<std::string>{"A", "B"})) << "the cancelled drag kept the live reorder";
}

TEST(CancelledPointerGestureTests, ACancelledLeftwardTabDragInItsOwnBarPutsTheTabOrderFromThePressBack)
{
    DockFixture f;
    if (!f.Build())
        GTEST_SKIP() << "No device";
    ASSERT_NE(f.TabB, nullptr);
    const float x = CenterX(*f.TabB);
    const float y = CenterY(*f.TabB);
    f.H.MoveTo(x, y);
    f.H.Press(true);
    f.H.MoveTo(x - 40.0f, y);
    f.H.MoveTo(x - 110.0f, y);
    ASSERT_EQ(f.LeftTabs(), (std::vector<std::string>{"B", "A"})) << "the drag did not reorder the tabs live";

    f.H.CancelHeldPress(*f.TabB);
    EXPECT_EQ(f.LeftTabs(), (std::vector<std::string>{"A", "B"})) << "the cancelled drag kept the live reorder";
}

TEST(CancelledPointerGestureTests, AReleasedTabDragOnAnotherLeafMovesTheTabThere)
{
    DockFixture f;
    if (!f.Build())
        GTEST_SKIP() << "No device";
    ASSERT_NE(f.TabA, nullptr);
    ASSERT_NE(f.TabC, nullptr);
    f.H.MoveTo(CenterX(*f.TabA), CenterY(*f.TabA));
    f.H.Press(true);
    f.H.MoveTo(CenterX(*f.TabA), CenterY(*f.TabA) + 100.0f);
    f.H.MoveTo(CenterX(*f.TabC->GetParent()), CenterY(*f.TabC));
    f.H.Press(false);

    EXPECT_EQ(f.LeftTabs(), std::vector<std::string>{"B"}) << "the release did not move the tab";
}

TEST(CancelledPointerGestureTests, ACancelledListRowPressDoesNotStartADragOnALaterMove)
{
    UniformRows provider;
    auto view = std::make_unique<ListView>();
    ListView* list = view.get();
    list->Style().Set(Style::Width, StyleLength::Px(200.0f)).Set(Style::Height, StyleLength::Px(100.0f));
    list->SetDataProvider(&provider);
    list->SetDragPayloadBuilder(MakeRowPayload);
    auto root = std::make_unique<UIElement>();
    root->AddChild(std::move(view));
    PointerHarness h;
    if (!h.Build(std::move(root)))
        GTEST_SKIP() << "No device";
    const UIElement* row = list->GetCellForIndex(0);
    ASSERT_NE(row, nullptr);
    h.MoveTo(CenterX(*row), CenterY(*row));
    h.Press(true);

    h.CancelHeldPress(*list);
    h.MoveTo(CenterX(*row), CenterY(*row) + 30.0f);
    EXPECT_FALSE(h.IsDragDropActive()) << "a move with the button up started a drag";
}

TEST(CancelledPointerGestureTests, AReleasedListRowDragEndsTheDragAndALaterMoveStartsNone)
{
    UniformRows provider;
    auto view = std::make_unique<ListView>();
    ListView* list = view.get();
    list->Style().Set(Style::Width, StyleLength::Px(200.0f)).Set(Style::Height, StyleLength::Px(100.0f));
    list->SetDataProvider(&provider);
    list->SetDragPayloadBuilder(MakeRowPayload);
    auto root = std::make_unique<UIElement>();
    root->AddChild(std::move(view));
    PointerHarness h;
    if (!h.Build(std::move(root)))
        GTEST_SKIP() << "No device";
    const UIElement* row = list->GetCellForIndex(0);
    ASSERT_NE(row, nullptr);
    h.MoveTo(CenterX(*row), CenterY(*row));
    h.Press(true);
    h.MoveTo(CenterX(*row), CenterY(*row) + 30.0f);
    ASSERT_TRUE(h.IsDragDropActive()) << "the held press did not start a drag";

    h.Press(false);
    EXPECT_FALSE(h.IsDragDropActive()) << "the release did not end the drag";
    h.MoveTo(CenterX(*row), CenterY(*row) + 60.0f);
    EXPECT_FALSE(h.IsDragDropActive()) << "a move with the button up started a drag";
}

TEST(CancelledPointerGestureTests, ACancelledGridCellPressDoesNotStartADragOnALaterMove)
{
    UniformCells provider;
    auto view = std::make_unique<GridView>();
    GridView* grid = view.get();
    grid->Style().Set(Style::Width, StyleLength::Px(300.0f)).Set(Style::Height, StyleLength::Px(260.0f));
    grid->SetDataProvider(&provider);
    grid->SetDragPayloadBuilder(MakeRowPayload);
    auto root = std::make_unique<UIElement>();
    root->AddChild(std::move(view));
    PointerHarness h;
    if (!h.Build(std::move(root)))
        GTEST_SKIP() << "No device";
    const float x = grid->GetLayoutX() + 40.0f;
    const float y = grid->GetLayoutY() + 40.0f;
    h.MoveTo(x, y);
    h.Press(true);

    h.CancelHeldPress(*grid);
    h.MoveTo(x + 20.0f, y + 20.0f);
    EXPECT_FALSE(h.IsDragDropActive()) << "a move with the button up started a drag";
}

TEST(CancelledPointerGestureTests, AReleasedGridCellDragEndsTheDragAndALaterMoveStartsNone)
{
    UniformCells provider;
    auto view = std::make_unique<GridView>();
    GridView* grid = view.get();
    grid->Style().Set(Style::Width, StyleLength::Px(300.0f)).Set(Style::Height, StyleLength::Px(260.0f));
    grid->SetDataProvider(&provider);
    grid->SetDragPayloadBuilder(MakeRowPayload);
    auto root = std::make_unique<UIElement>();
    root->AddChild(std::move(view));
    PointerHarness h;
    if (!h.Build(std::move(root)))
        GTEST_SKIP() << "No device";
    const float x = grid->GetLayoutX() + 40.0f;
    const float y = grid->GetLayoutY() + 40.0f;
    h.MoveTo(x, y);
    h.Press(true);
    h.MoveTo(x + 20.0f, y + 20.0f);
    ASSERT_TRUE(h.IsDragDropActive()) << "the held press did not start a drag";

    h.Press(false);
    EXPECT_FALSE(h.IsDragDropActive()) << "the release did not end the drag";
    h.MoveTo(x + 40.0f, y + 20.0f);
    EXPECT_FALSE(h.IsDragDropActive()) << "a move with the button up started a drag";
}

TEST(CancelledPointerGestureTests, ACancelledTreeRowPressDoesNotStartADragOnALaterMove)
{
    TreeFixture f;
    if (!f.Build([](TreeView& tree) { tree.SetDragPayloadBuilder([](TreeId) { return MakeRowPayload(); }); }))
        GTEST_SKIP() << "No device";
    const UIElement* row = f.Row(2);
    ASSERT_NE(row, nullptr);
    f.H.MoveTo(CenterX(*row), CenterY(*row));
    f.H.Press(true);

    f.H.CancelHeldPress(*f.Tree);
    f.H.MoveTo(CenterX(*row), CenterY(*row) + 30.0f);
    EXPECT_FALSE(f.H.IsDragDropActive()) << "a move with the button up started a drag";
}

TEST(CancelledPointerGestureTests, ACancelledTreeRowPressSelectsNothingAndClearsThePressHighlight)
{
    TreeFixture f;
    if (!f.Build([](TreeView& tree) { tree.SetSelectOnMouseUp(true); }))
        GTEST_SKIP() << "No device";
    const UIElement* row = f.Row(2);
    ASSERT_NE(row, nullptr);
    f.H.MoveTo(CenterX(*row), CenterY(*row));
    f.H.Press(true);
    ASSERT_TRUE(f.Row(2)->HasClass("selected")) << "the press did not highlight the row";

    f.H.CancelHeldPress(*f.Tree);
    EXPECT_FALSE(f.Selection.IsSelected(2)) << "the cancelled press selected the row";
    EXPECT_FALSE(f.Row(2)->HasClass("selected")) << "the cancelled press kept its highlight";
}

TEST(CancelledPointerGestureTests, ACancelledTreeIconDragDoesNotSetTheIconOfARowALaterMoveCrosses)
{
    std::vector<TreeId> clicked;
    std::vector<TreeId> set;
    TreeFixture f;
    if (!f.Build([&clicked, &set](TreeView& tree) {
            tree.SetOnIconClicked([&clicked](TreeId id, UIElement*) { clicked.push_back(id); });
            tree.SetOnIconStateCheck([](TreeId) { return true; });
            tree.SetOnIconStateSet([&set](TreeId id, bool, UIElement*) { set.push_back(id); });
        }))
        GTEST_SKIP() << "No device";
    const UIElement* first = f.Row(2);
    const UIElement* second = f.Row(3);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    // The icon sits at the start of the title, after the row's indent and foldout.
    const float iconX = f.Tree->FindBoundRowTitle(2)->GetLayoutX() + 4.0f;
    f.H.MoveTo(iconX, CenterY(*first));
    f.H.Press(true);
    ASSERT_EQ(clicked, std::vector<TreeId>{2}) << "the press did not start an icon drag";

    f.H.CancelHeldPress(*f.Tree);
    f.H.MoveTo(iconX, CenterY(*second));
    EXPECT_TRUE(set.empty()) << "a move with the button up set the icon of the row it crossed";
}

TEST(CancelledPointerGestureTests, ACancelledTreeLockDragDoesNotLockARowALaterMoveCrosses)
{
    std::vector<TreeId> clicked;
    std::vector<TreeId> set;
    TreeFixture f;
    if (!f.Build([&clicked, &set](TreeView& tree) {
            tree.SetOnLockClicked([&clicked](TreeId id, UIElement*) { clicked.push_back(id); });
            tree.SetOnLockStateCheck([](TreeId) { return true; });
            tree.SetOnLockStateSet([&set](TreeId id, bool, UIElement*) { set.push_back(id); });
        }))
        GTEST_SKIP() << "No device";
    const UIElement* first = f.Row(2);
    const UIElement* second = f.Row(3);
    const UIElement* lock = f.Lock(2);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_NE(lock, nullptr);
    const float lockX = CenterX(*lock);
    f.H.MoveTo(lockX, CenterY(*first));
    f.H.Press(true);
    ASSERT_EQ(clicked, std::vector<TreeId>{2}) << "the press did not start a lock drag";

    f.H.CancelHeldPress(*f.Tree);
    f.H.MoveTo(lockX, CenterY(*second));
    EXPECT_TRUE(set.empty()) << "a move with the button up locked the row it crossed";
}

TEST(CancelledPointerGestureTests, AReleasedTreeRowPressSelectsTheRowAndALaterMoveStartsNoDrag)
{
    TreeFixture f;
    if (!f.Build([](TreeView& tree) {
            tree.SetSelectOnMouseUp(true);
            tree.SetDragPayloadBuilder([](TreeId) { return MakeRowPayload(); });
        }))
        GTEST_SKIP() << "No device";
    const UIElement* row = f.Row(2);
    ASSERT_NE(row, nullptr);
    f.H.MoveTo(CenterX(*row), CenterY(*row));
    f.H.Press(true);
    ASSERT_FALSE(f.Selection.IsSelected(2)) << "the tree selected on press; the test is vacuous";

    f.H.Press(false);
    EXPECT_TRUE(f.Selection.IsSelected(2)) << "the release did not commit the selection";
    f.H.MoveTo(CenterX(*row), CenterY(*row) + 30.0f);
    EXPECT_FALSE(f.H.IsDragDropActive()) << "a move with the button up started a drag";
}

TEST(CancelledPointerGestureTests, ACancelledColumnResizePutsTheWidthFromThePressBackInTheHeaderAndTheBody)
{
    TableFixture f;
    if (!f.Build())
        GTEST_SKIP() << "No device";
    ASSERT_NE(f.Header, nullptr);
    ASSERT_NE(f.Divider, nullptr);
    ASSERT_FLOAT_EQ(f.FirstBodyCellWidth(), 100.0f);
    const float y = CenterY(*f.Divider);
    f.H.MoveTo(CenterX(*f.Divider), y);
    f.H.Press(true);
    f.H.MoveTo(CenterX(*f.Divider) + 40.0f, y);
    ASSERT_FLOAT_EQ(f.FirstColumnSize(), 140.0f) << "the press did not resize the column";

    f.H.CancelHeldPress(*f.Header);
    EXPECT_FLOAT_EQ(f.FirstColumnSize(), 100.0f) << "the cancelled resize kept the dragged width";
    EXPECT_FLOAT_EQ(f.FirstBodyCellWidth(), 100.0f) << "the body kept the dragged width";

    f.H.MoveTo(CenterX(*f.Divider) + 60.0f, y);
    EXPECT_FLOAT_EQ(f.FirstColumnSize(), 100.0f) << "a move with the button up resized the column";
}
