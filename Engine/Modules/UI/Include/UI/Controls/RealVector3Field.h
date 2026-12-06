#pragma once

#include "UI/Controls/BaseField.h"
#include "UI/Controls/Label.h"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <type_traits>

namespace GameEngine {

// Typed field for one three-axis value through three number fields (X, Y, Z). `TComponentField` is a
// RealNumberField; `kX`, `kY` and `kZ` point at the axes of `TVector`.
template <typename TVector, typename TComponentField, auto kX, auto kY, auto kZ>
class RealVector3Field : public Field<TVector>
{
public:
    using ValueType = TVector;
    using ComponentType = typename TComponentField::ValueType;
    using AxisMember = ComponentType TVector::*;

    static_assert(std::is_same_v<decltype(kX), AxisMember> && std::is_same_v<decltype(kY), AxisMember> &&
                      std::is_same_v<decltype(kZ), AxisMember>,
                  "kX, kY and kZ point at members of TVector of the component field's value type");

    /// A label drag begins past this horizontal distance from the press. Below it the press is a
    /// click: the value does not move and nothing commits.
    static constexpr float kLabelDragThresholdPx = 3.0f;
    /// The value change per pixel of a label drag.
    static constexpr float kLabelDragSensitivity = 0.1f;

    RealVector3Field();

    // Override to keep child TextFields in sync with the stored value.
    void SetValue(const ValueType& v) override;

    // Give stable ids to the component fields (X/Y/Z) for automation and tooling.
    // This is optional; if not called, component ids remain auto-generated.
    void ConfigureComponentIds(const std::string& baseId);

    /** Set value used when user double-clicks a component label (X/Y/Z) without dragging. Default (0,0,0). */
    void SetDefaultValue(const ValueType& v) { m_DefaultValue = v; }
    const ValueType& GetDefaultValue() const { return m_DefaultValue; }

    // Clamp every component's user edits to [min, max] (see RealNumberField::SetValueRange).
    // Fields are pooled and rebound, so every bind must set or clear the range.
    void SetComponentValueRange(ComponentType min, ComponentType max);
    void ClearComponentValueRange();

    // Inspector three-axis fields scrub from the X/Y/Z labels. Graph node fields
    // scrub the numeric boxes instead; labels stay clickable for double-click reset.
    void SetLabelDragEnabled(bool enabled);
    bool IsLabelDragEnabled() const { return m_LabelDragEnabled; }
    void EnableComponentDragToChange();

    /** Runs in place of ValueChanged when an edit of one axis ends at its start: Escape after typing, or a
        cancelled axis label drag. The field then holds the start value; the host puts back what its previews
        wrote. Without it, ValueChanged announces the start value. A cancelled scrub of an axis number box
        (EnableComponentDragToChange) still ends with ValueChanged. */
    void SetOnCancel(std::function<void()> onCancel);

    /// The width at which each axis box shows the widest short form with no cut, in logical px: the field's padding,
    /// gaps, margins and letters from the style, plus three boxes as wide as the widest box needs
    /// (RealNumberField::WidthToShowAnyShortForm). No value and no layout of the boxes reach it. A value under 1000
    /// has no short form and can still show its leading digits and the cut mark at this width. Empty when a box has
    /// no editor or no font.
    std::optional<float> WidthToShowEveryShortForm();

private:
    static float LetterWidth(const UIElement& letter);
    void AddAxis(const char* axisName, const char* labelClass, const char* componentClass, AxisMember axis,
                 Label*& outLabel, TComponentField*& outField);
    void OnComponentChanged(bool isFinal);
    // The stored value with each axis that has a field replaced by that field's value.
    ValueType ReadComponentValues() const;
    void SetupLabelDrag(Label* label, TComponentField* field, AxisMember axis);
    void OnLabelMouseDown(UIEvent& e, Label* label, TComponentField* field, AxisMember axis);
    void OnLabelMouseMove(UIEvent& e, TComponentField* field);
    void OnLabelMouseUp(UIEvent& e, Label* label, TComponentField* field);
    void CancelLabelDrag(UIEvent& e, Label* label, TComponentField* field);

    Label* m_LabelX = nullptr;
    Label* m_LabelY = nullptr;
    Label* m_LabelZ = nullptr;
    TComponentField* m_X = nullptr;
    TComponentField* m_Y = nullptr;
    TComponentField* m_Z = nullptr;
    bool m_SuppressCallbacks = false;
    bool m_LabelDragEnabled = true;

    ValueType m_DefaultValue{};

    // Drag-to-adjust state
    Label* m_DraggingLabel = nullptr;
    TComponentField* m_DraggingField = nullptr;
    float m_DragStartX = 0.0f;
    ComponentType m_DragStartValue = 0;
    bool m_LabelDragDidMove = false;
    std::chrono::steady_clock::time_point m_LastLabelMouseDownTime{};
};

} // namespace GameEngine

#include "UI/Controls/RealVector3Field.inl"
