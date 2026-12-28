#pragma once

#include "Events/Event.h"
#include "Inspectors/Spline/PointList/SplinePointTarget.h"
#include "UI/UIElement.h"

#include <functional>
#include <memory>

namespace GameEngine
{
class Foldout;
class IntField;
class Label;
} // namespace GameEngine

namespace GameEngine::Editor::SceneTools
{
class SplineInteractionState;
}

namespace GameEngine::Editor
{

class SplinePointList;

/// The control points in the Spline section of the Inspector: the step buttons and the number of the selected point,
/// and a foldout with the list of the points. The list is built when the foldout first opens. A point selected in the
/// Scene View opens the foldout at that point, and no selection closes it.
class SplinePointSection final : public UIElement
{
  public:
    /// `rowsChanged` tells the Inspector that a selection added or deleted rows, or opened or closed the list
    /// (InspectorContext::OnRowsChanged).
    SplinePointSection(const SplinePointTarget& target, std::function<void()> rowsChanged);

  private:
    void AddStepRow();
    void AddFoldout();
    void Step(int32 direction);
    void SelectTypedPoint();
    void OnSelectionChanged();
    void FollowSelection();
    void ShowSelection();
    int32 ShownPoint() const;
    bool IsListOpen() const;
    uint32 PointCount() const;

    SplinePointTarget m_Target;
    std::function<void()> m_RowsChanged;
    std::shared_ptr<SceneTools::SplineInteractionState> m_State;
    EventSubscription m_SelectionChanged;
    IntField* m_Index = nullptr;
    Label* m_Last = nullptr;
    Foldout* m_Foldout = nullptr;
    SplinePointList* m_List = nullptr;
};

} // namespace GameEngine::Editor
