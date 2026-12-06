#pragma once

#include "UI/Controls/DockPanel.h"
#include "Events/Event.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace GameEngine {

class Button;
class ConfirmActionModal;
class Label;
class ScrollView;
class UIElement;

namespace Editor { class UndoRedoService; }

/// The Undo History panel: every step of every branch as a tree, the current step marked, a held drag
/// as a pending row after it. A click on a row goes to that step.
class UndoHistoryPanel : public DockPanel
{
  public:
    std::string_view DeclaredTabIconClass() const override { return "undo-icon"; }

    UndoHistoryPanel();
    ~UndoHistoryPanel() override;

    void SetUndoRedoService(Editor::UndoRedoService* undo);
    /// Builds the rows again. A hidden panel only notes that it is stale and builds when it is shown.
    void Rebuild();
    void OnOwnerManagerChanged(UIManager* owner) override;
    void OnMountVisibilityChanged(bool isVisible) override;
    void OnPostLayout() override;

  private:
    // One row of the tree, planned before any element is built.
    struct RowPlan;

    static std::vector<RowPlan> PlanHistoryRows(const Editor::UndoRedoService& undo);
    static std::string RowTooltip(const RowPlan& plan, const std::string& title);

    void BuildUI();
    std::string RowTitle(const RowPlan& plan) const;
    void AddRow(const RowPlan& plan);
    void AddEmptyHint();
    void AddErrorNotice();
    void UpdateHeader();
    void RequestClear();
    // Scrolls the list the least distance that shows the row to reveal. Runs after a layout, because a
    // rebuild replaces the rows and their places are known only then.
    void RevealRow();

    Editor::UndoRedoService* m_Undo = nullptr;
    EventSubscription m_HistoryChanged;
    bool m_RebuildQueued = false;
    bool m_Hidden = false;
    bool m_Stale = false;
    bool m_RevealPending = false;

    ScrollView* m_ScrollView = nullptr;
    UIElement* m_List = nullptr;
    // The current step's row, or the pending row after it; replaced by every rebuild.
    UIElement* m_RevealTarget = nullptr;
    Label* m_CountLabel = nullptr;
    Button* m_BackBtn = nullptr;
    Button* m_ForwardBtn = nullptr;
    Button* m_ClearBtn = nullptr;
    ConfirmActionModal* m_ClearConfirm = nullptr;
};

} // namespace GameEngine
