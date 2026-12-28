#pragma once

#include "Inspectors/Spline/PointList/SplinePointTarget.h"
#include "UI/UIElement.h"

namespace GameEngine
{
class FloatField;
class Vector3Field;
} // namespace GameEngine

namespace GameEngine::Editor
{

/// The value rows of one control point of a spline, and the button that deletes the point.
class SplinePointFields final : public UIElement
{
  public:
    /// `point` is an index of the target's points.
    SplinePointFields(const SplinePointTarget& target, uint32 point);

    /// Shows the values that the spline holds now.
    void Refresh();

  private:
    void AddDeleteRow(bool canDelete);
    void DeletePoint();

    SplinePointTarget m_Target;
    uint32 m_Point = 0;
    Vector3Field* m_Location = nullptr;
    Vector3Field* m_Rotation = nullptr;
    Vector3Field* m_Scale = nullptr;
    Vector3Field* m_TangentIn = nullptr; // the tangents of a Bezier spline only
    Vector3Field* m_TangentOut = nullptr;
    FloatField* m_Radius = nullptr;
    FloatField* m_Roll = nullptr;
};

} // namespace GameEngine::Editor
