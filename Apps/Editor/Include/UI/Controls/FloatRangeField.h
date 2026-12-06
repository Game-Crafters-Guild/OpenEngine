#pragma once

#include "UI/UIElement.h"

#include <functional>

namespace GameEngine
{
class FloatField;
}

namespace GameEngine::EditorUI
{

/// A range of two float values on one line: the first value, the word "to", then the second value. The first value
/// can be above the second. A drag on a value scrubs it and reports each step through the changing handler; the drag
/// end and a typed value report through the changed handler. Each handler gets both values. A layout declares it as
/// <FloatRangeField/>. The look comes from UI/controls/FloatRangeField/FloatRangeField.css.
class FloatRangeField final : public UIElement
{
  public:
    using RangeHandler = std::function<void(float first, float second)>;

    FloatRangeField();

    /// Shows the two values and reports nothing.
    void SetRange(float first, float second);

    /// Sets the call for each drag step of either value.
    void SetOnRangeChanging(RangeHandler handler);

    /// Sets the call for a committed value: a drag end or a typed value.
    void SetOnRangeChanged(RangeHandler handler);

    /// The field of the first value; null when the layout file did not load.
    FloatField* GetFirstField() const { return m_First; }

    /// The field of the second value; null when the layout file did not load.
    FloatField* GetSecondField() const { return m_Second; }

  private:
    void Report(const RangeHandler& handler, float first, float second) const;

    RangeHandler m_OnRangeChanging;
    RangeHandler m_OnRangeChanged;
    FloatField* m_First = nullptr;
    FloatField* m_Second = nullptr;
};

} // namespace GameEngine::EditorUI
