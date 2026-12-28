#pragma once

#include "UI/Controls/DockPanel.h"
#include "Events/Event.h"
#include "Panels/UndoHistory/HistoryRowPlan.h"

#include <array>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine {

class Button;
class ConfirmActionModal;
class Label;
class ListView;
class UIElement;

namespace Editor
{
class HistoryRow;
class UndoRedoService;
}

/// The Undo History panel: every step of every branch as a tree, the current step marked, a held drag
/// as a pending row after it. A click on a row goes to that step. The list has elements only for the rows in view.
class UndoHistoryPanel : public DockPanel
{
  public:
    std::string_view DeclaredTabIconClass() const override { return "undo-icon"; }

    UndoHistoryPanel();
    ~UndoHistoryPanel() override;

    /// The history whose steps the panel shows. The panel has rows only from the time a Mount shows it.
    void SetUndoRedoService(Editor::UndoRedoService* undo);
    void OnOwnerManagerChanged(UIManager* owner) override;
    void OnMountVisibilityChanged(bool isVisible) override;
    void OnPostLayout() override;

  private:
    class RowProvider;

    void BuildUI();
    // Notes that the rows no longer show the history. A shown panel builds them once in the next UI update.
    void InvalidateRows();
    void QueueRowBuild();
    // Plans the rows again. The list then binds the rows in view.
    void BuildRows();
    std::unique_ptr<UIElement> MakeRow();
    void BindRow(UIElement* content, int index);
    // True for the row that shows the error of the last Undo or Redo, or the hint of an empty history.
    bool HasNotices(int index) const;
    // The element that shows the planned row; null when the row is out of view or its element is not bound yet.
    const Editor::HistoryRow* FindBoundRow(int index) const;
    // Takes the heights of the rows in view from the last layout. True when one changed.
    bool MeasureRows();
    void UpdateHeader();
    void RequestClear();

    Editor::UndoRedoService* m_Undo = nullptr;
    EventSubscription m_HistoryChanged;
    bool m_Shown = false;
    bool m_RowsAreOld = true;
    bool m_RowBuildQueued = false;
    // The list has still to scroll to m_CurrentRow.
    bool m_RevealPending = false;

    std::vector<Editor::HistoryRowPlan> m_Rows;
    // The current step's row, or the pending row after it; -1 for none.
    int m_CurrentRow = -1;
    std::string m_Error;
    bool m_ShowsEmptyHint = false;
    // The height of each class of rows (HistoryRowHeightClass). The default font gives these; another font or text
    // size gives others, which MeasureRows takes from the layout.
    std::array<float, Editor::kHistoryRowHeightClassCount> m_StepHeights = {28.0f, 40.0f, 25.0f, 40.0f, 29.0f, 44.0f};
    // The height of the notices under the current step; they wrap, so it follows the width of the panel.
    float m_NoticesHeight = 0.0f;
    std::unique_ptr<RowProvider> m_RowProvider;

    ListView* m_List = nullptr;
    Label* m_CountLabel = nullptr;
    Button* m_BackBtn = nullptr;
    Button* m_ForwardBtn = nullptr;
    Button* m_ClearBtn = nullptr;
    ConfirmActionModal* m_ClearConfirm = nullptr;
};

} // namespace GameEngine
