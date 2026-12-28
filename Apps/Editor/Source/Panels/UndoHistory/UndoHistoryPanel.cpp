#include "Panels/UndoHistory/UndoHistoryPanel.h"

#include "Panels/ConfirmActionModal.h"
#include "Panels/UndoHistory/HistoryRow.h"
#include "Types/StringId.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ListView.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <bitset>
#include <cmath>
#include <format>
#include <string_view>
#include <utility>

namespace GameEngine {

namespace {

constexpr const char* kClearTooltip = "Remove every step of every branch. Clear cannot be undone.";
constexpr const char* kNothingToClear = "Nothing to clear.";

} // namespace

// The rows of the plan as the list asks for them. The list keeps id 0 for no row, and the starting state can have the
// id 0, so each id is the step's id plus 1.
class UndoHistoryPanel::RowProvider final : public ListChangeTrackingProvider
{
  public:
    explicit RowProvider(const UndoHistoryPanel& panel) : m_Panel(panel) {}

    int GetItemCount() const override { return static_cast<int>(m_Panel.m_Rows.size()); }
    ListId GetItemId(int index) const override
    {
        return index >= 0 && index < GetItemCount() ? m_Panel.m_Rows[static_cast<std::size_t>(index)].Id + 1 : 0;
    }
    // Rounded down: a row a part of a pixel taller than its place leaves no gap in the lines of the gutter.
    float GetItemHeight(int index) const override
    {
        if (index < 0 || index >= GetItemCount())
            return 0.0f;
        const Editor::HistoryRowPlan& plan = m_Panel.m_Rows[static_cast<std::size_t>(index)];
        const float step = m_Panel.m_StepHeights[Editor::HistoryRowHeightClass(plan)];
        return std::floor(m_Panel.HasNotices(index) ? step + m_Panel.m_NoticesHeight : step);
    }

  private:
    const UndoHistoryPanel& m_Panel;
};

UndoHistoryPanel::UndoHistoryPanel()
    : DockPanel("Undo History"), m_RowProvider(std::make_unique<RowProvider>(*this))
{
    BuildUI();
}

UndoHistoryPanel::~UndoHistoryPanel()
{
    // The list is destroyed after the members of this panel, so it lets go of the provider first.
    if (m_List)
        m_List->SetDataProvider(nullptr);
}

void UndoHistoryPanel::SetUndoRedoService(Editor::UndoRedoService* undo)
{
    if (m_Undo == undo)
        return;
    m_HistoryChanged.Reset();
    m_Undo = undo;
    if (m_Undo)
        m_HistoryChanged = m_Undo->HistoryChanged().Subscribe([this] { InvalidateRows(); });
    InvalidateRows();
}

void UndoHistoryPanel::BuildUI()
{
    constexpr std::string_view required[] = {"HistoryList", "HistoryCount", "HistoryUndo", "HistoryRedo", "HistoryClear"};
    auto root = Editor::ControlLayoutLoader::Load("UI/controls/UndoHistory/UndoHistory.uxml", required);
    if (!root)
        return;
    root->RequestSubtreeStyleAssetPath("UI/controls/UndoHistory/UndoHistory.css", "editor");
    m_List = dynamic_cast<ListView*>(root->FindById(HashStringId("HistoryList")));
    if (m_List)
    {
        m_List->SetDataProvider(m_RowProvider.get());
        m_List->SetItemFactory([this](ListId, IListDataProvider*) { return MakeRow(); });
        m_List->SetItemBinder([this](UIElement* row, ListId, int index, IListDataProvider*) { BindRow(row, index); });
    }
    m_CountLabel = dynamic_cast<Label*>(root->FindById(HashStringId("HistoryCount")));
    m_BackBtn = dynamic_cast<Button*>(root->FindById(HashStringId("HistoryUndo")));
    m_ForwardBtn = dynamic_cast<Button*>(root->FindById(HashStringId("HistoryRedo")));
    m_ClearBtn = dynamic_cast<Button*>(root->FindById(HashStringId("HistoryClear")));
    if (m_BackBtn)
        m_BackBtn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { if (m_Undo) m_Undo->Undo(); });
    if (m_ForwardBtn)
        m_ForwardBtn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { if (m_Undo) m_Undo->Redo(); });
    if (m_ClearBtn)
        m_ClearBtn->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { RequestClear(); });
    AddChild(std::move(root));
}

void UndoHistoryPanel::RequestClear()
{
    if (!m_Undo)
        return;
    const std::size_t steps = m_Undo->GetHistoryNodes().size();
    if (steps <= 1)
    {
        m_Undo->Clear();
        return;
    }
    if (!m_ClearConfirm)
    {
        auto modal = std::make_unique<ConfirmActionModal>();
        m_ClearConfirm = modal.get();
        m_ClearConfirm->SetId("HistoryClearConfirm");
        AddChild(std::move(modal));
        m_ClearConfirm->SetOnConfirm([this] { if (m_Undo) m_Undo->Clear(); });
    }
    m_ClearConfirm->Show("Clear the undo history?",
                         std::format("This removes all {} steps of every branch. Clear cannot be undone.", steps),
                         "Clear");
}

std::unique_ptr<UIElement> UndoHistoryPanel::MakeRow()
{
    return std::make_unique<Editor::HistoryRow>([this](Editor::HistoryGraph::NodeId id)
    {
        if (m_Undo)
            m_Undo->Checkout(id);
    });
}

void UndoHistoryPanel::BindRow(UIElement* content, int index)
{
    if (!m_Undo || index < 0 || index >= static_cast<int>(m_Rows.size()))
        return;
    auto* row = static_cast<Editor::HistoryRow*>(content);
    row->Show(m_Rows[static_cast<std::size_t>(index)], *m_Undo);
    const bool notices = HasNotices(index);
    row->ShowNotices(notices ? m_Error : std::string{}, notices && m_ShowsEmptyHint);
}

bool UndoHistoryPanel::HasNotices(int index) const
{
    return index == m_CurrentRow && (!m_Error.empty() || m_ShowsEmptyHint);
}

const Editor::HistoryRow* UndoHistoryPanel::FindBoundRow(int index) const
{
    const UIElement* cell = m_List->GetCellForIndex(index);
    if (!cell || cell->GetChildren().empty())
        return nullptr;
    const auto* row = static_cast<const Editor::HistoryRow*>(cell->GetChildren().front().get());
    return row->GetStepId() == m_Rows[static_cast<std::size_t>(index)].Id ? row : nullptr;
}

void UndoHistoryPanel::OnOwnerManagerChanged(UIManager* owner)
{
    DockPanel::OnOwnerManagerChanged(owner);
    // The new manager does not run a build that waits in the queue of the previous one.
    m_RowBuildQueued = false;
    QueueRowBuild();
}

void UndoHistoryPanel::OnMountVisibilityChanged(bool isVisible)
{
    DockPanel::OnMountVisibilityChanged(isVisible);
    m_Shown = isVisible;
    // A queued build can be dropped while this panel is unmounted, so it does not count when the panel is back.
    m_RowBuildQueued = false;
    if (!m_Shown)
        return;
    if (m_RowsAreOld)
        BuildRows();
    // The list drops a change that it gets while the panel is unmounted, so it binds its rows again.
    if (m_List)
        m_List->InvalidateVirtualization();
}

void UndoHistoryPanel::OnPostLayout()
{
    DockPanel::OnPostLayout();
    if (!m_List || m_Rows.empty())
        return;
    const bool heightsChanged = MeasureRows();
    // A list without a height gets a layout when it has one, and scrolls then.
    if (!m_RevealPending || m_List->GetViewportHeight() <= 0.0f)
        return;
    m_List->ScrollIndexIntoView(m_CurrentRow);
    // The row has its place when the list shows it and no height above it changed.
    m_RevealPending = heightsChanged || !FindBoundRow(m_CurrentRow);
    if (m_RevealPending)
        RequestRelayout();
}

bool UndoHistoryPanel::MeasureRows()
{
    // The first row in view of each class gives the height of the class.
    std::bitset<Editor::kHistoryRowHeightClassCount> measured;
    bool changed = false;
    const int first = std::max(m_List->GetFirstVisibleIndex(), 0);
    const int end = std::min(first + m_List->GetVisibleCount(), static_cast<int>(m_Rows.size()));
    for (int index = first; index < end; ++index)
    {
        const Editor::HistoryRow* row = FindBoundRow(index);
        if (!row || row->GetStepHeight() <= 0.0f)
            continue;
        const std::size_t heightClass = row->GetHeightClass();
        if (!measured.test(heightClass))
        {
            measured.set(heightClass);
            changed |= std::exchange(m_StepHeights[heightClass], row->GetStepHeight()) != row->GetStepHeight();
        }
        if (HasNotices(index))
            changed |= std::exchange(m_NoticesHeight, row->GetNoticesHeight()) != row->GetNoticesHeight();
    }
    if (changed)
        m_RowProvider->MarkAllChanged();
    return changed;
}

void UndoHistoryPanel::UpdateHeader()
{
    const std::size_t count = m_Undo ? m_Undo->GetHistoryNodes().size() : 0;
    if (m_CountLabel)
        m_CountLabel->SetText(std::to_string(count) + (count == 1 ? " step" : " steps"));
    if (m_ClearBtn)
    {
        m_ClearBtn->SetEnabled(count > 0);
        m_ClearBtn->SetTooltip(count > 0 ? kClearTooltip : kNothingToClear);
    }
    using StepTitle = Editor::UndoRedoService::StepTitle;
    if (m_BackBtn)
    {
        const StepTitle undone = m_Undo ? m_Undo->GetNextUndoStep() : StepTitle{};
        m_BackBtn->SetEnabled(undone.Number != 0);
        m_BackBtn->SetTooltip(undone.Number == 0 ? std::string("Nothing to undo.")
                                                 : std::format("Undo step {} ({}).", undone.Number, undone.Title));
    }
    if (!m_ForwardBtn)
        return;
    const StepTitle next = m_Undo ? m_Undo->GetNextRedoStep() : StepTitle{};
    m_ForwardBtn->SetEnabled(next.Number != 0);
    m_ForwardBtn->SetTooltip(next.Number == 0
                                 ? std::string("Nothing to redo.")
                                 : std::format("Redo step {} ({}).\nAt a fork, Redo follows the branch visited last.",
                                               next.Number, next.Title));
}

void UndoHistoryPanel::InvalidateRows()
{
    m_RowsAreOld = true;
    QueueRowBuild();
}

void UndoHistoryPanel::QueueRowBuild()
{
    if (!m_Shown || !m_RowsAreOld || m_RowBuildQueued)
        return;
    m_RowBuildQueued = PostSafeAction([this]
    {
        m_RowBuildQueued = false;
        if (m_Shown && m_RowsAreOld)
            BuildRows();
    });
}

void UndoHistoryPanel::BuildRows()
{
    if (!m_List)
        return;
    m_RowsAreOld = false;
    m_Rows = m_Undo ? Editor::PlanHistoryRows(*m_Undo) : std::vector<Editor::HistoryRowPlan>{};
    const bool pending = m_Undo && m_Undo->GetPendingActionId() != 0;
    const auto current = std::find_if(m_Rows.begin(), m_Rows.end(), [pending](const Editor::HistoryRowPlan& row)
    {
        return pending ? row.Kind == Editor::HistoryRowKind::Pending : row.Current;
    });
    m_CurrentRow = current != m_Rows.end() ? static_cast<int>(current - m_Rows.begin()) : -1;
    m_ShowsEmptyHint = m_Undo && !pending && m_Undo->GetHistoryNodes().empty();
    m_Error = m_Undo ? m_Undo->GetLastError() : std::string{};
    m_RowProvider->MarkAllChanged();
    UpdateHeader();
    m_RevealPending = m_CurrentRow >= 0;
    if (!m_RevealPending)
        return;
    // Page Up and Page Down go on from the list's selected row.
    m_List->SetSelectedIndex(m_CurrentRow, /*scrollIntoView=*/false);
    // Only a layout serves the scroll, and new contents of the rows alone ask for none.
    RequestRelayout();
}

} // namespace GameEngine
