#pragma once

#include "Panels/UndoHistory/HistoryRowPlan.h"
#include "UI/UIElement.h"

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace GameEngine
{
class Button;
class Label;
namespace EditorUI
{
class InspectorNotice;
}
} // namespace GameEngine

namespace GameEngine::Editor
{
class UndoRedoService;

/// A row of the Undo History panel's list: the gutter with the lines of the branches, and the number, the title and the
/// detail of one step. The list binds a row to another step when the user scrolls, so a row keeps all its parts and
/// hides the ones that its step does not use. Layout: UI/controls/UndoHistory/HistoryRevision.uxml and HistoryLane.uxml.
class HistoryRow final : public UIElement
{
  public:
    using StepHandler = std::function<void(HistoryGraph::NodeId id)>;

    /// `onStepClicked` gets the step of a clicked row. The pending row is no step yet, so it takes no click.
    explicit HistoryRow(StepHandler onStepClicked);

    void Show(const HistoryRowPlan& plan, const UndoRedoService& undo);
    /// The notices under the step: `error` when it is not empty, and the hint of an empty history.
    void ShowNotices(const std::string& error, bool emptyHint);

    HistoryGraph::NodeId GetStepId() const { return m_StepId; }
    std::size_t GetHeightClass() const { return m_HeightClass; }
    /// The heights of the last layout, without the height that the list gives the row.
    float GetStepHeight() const;
    float GetNoticesHeight() const;

  private:
    // One column of the gutter.
    struct Lane
    {
        UIElement* Root = nullptr;
        UIElement* Up = nullptr;
        UIElement* Down = nullptr;
        UIElement* Left = nullptr;
        UIElement* Right = nullptr;
        UIElement* Mark = nullptr;
    };

    void ShowGutter(const std::vector<HistoryLaneParts>& lanes);
    bool AddLane();
    static void ShowLane(const Lane& lane, const HistoryLaneParts& parts);
    void ShowStateStyle(const HistoryRowPlan& plan, bool passedOver);
    void ShowBadge(const HistoryRowPlan& plan);

    StepHandler m_OnStepClicked;
    HistoryGraph::NodeId m_StepId = 0;
    std::size_t m_HeightClass = 0;
    bool m_TakesClick = false;

    // Null only when the layout did not load, which is logged. The other parts are then null too.
    Button* m_Step = nullptr;
    UIElement* m_Gutter = nullptr;
    UIElement* m_Content = nullptr;
    Label* m_Number = nullptr;
    Label* m_Title = nullptr;
    Label* m_Skipped = nullptr;
    Label* m_Details = nullptr;
    Label* m_Badge = nullptr;
    std::vector<Lane> m_Lanes;
    // Made when the row first shows them: only one row of the list has notices.
    EditorUI::InspectorNotice* m_ErrorNotice = nullptr;
    UIElement* m_EmptyHint = nullptr;
};

} // namespace GameEngine::Editor
