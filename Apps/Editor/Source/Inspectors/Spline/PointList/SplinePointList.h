#pragma once

#include "EditorChangeNotifications.h"
#include "Inspectors/Spline/PointList/SplinePointTarget.h"
#include "UI/UIElement.h"

#include <memory>

namespace GameEngine
{
class Label;
class ListView;
} // namespace GameEngine

namespace GameEngine::Editor
{

class SplinePointFields;

/// The control points of a spline in the Inspector: a list that has a row element only for each point in view, and
/// under it the name and the value rows of the selected point. A change of the spline updates the rows in place.
class SplinePointList final : public UIElement
{
  public:
    /// A click on a row selects the point's knot in the Scene View.
    explicit SplinePointList(const SplinePointTarget& target);
    ~SplinePointList() override;

    /// Selects the row of the point whose knot is selected in the Scene View and shows the point's values.
    void ShowSelection();

    /// The point whose value rows stand under the list, -1 for none.
    int32 ShownPoint() const { return m_ShownPoint; }

  private:
    class Rows;

    void SetUpRows();
    void ListenToEdits();
    void OnSplineChanged();
    void ShowHeading(int32 point);
    void ShowValues(int32 point);

    SplinePointTarget m_Target;
    std::unique_ptr<Rows> m_Rows;
    ListView* m_List = nullptr;
    Label* m_Heading = nullptr;
    UIElement* m_ValuesHost = nullptr;
    SplinePointFields* m_Values = nullptr;
    int32 m_ShownPoint = -1;
    EditorChangeNotifications::SubscriptionToken m_Subscription{};
};

} // namespace GameEngine::Editor
