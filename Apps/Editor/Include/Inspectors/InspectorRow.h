#pragma once

#include "Types/StringId.h"
#include "UI/UIElement.h"

#include <string>

namespace GameEngine
{

/// Adds `className` to `element` while `present`, and removes it otherwise.
inline void SetInspectorRowClass(UIElement& element, const std::string& className, bool present)
{
    if (present)
        element.AddClass(className);
    else
        element.RemoveClass(className);
}

/// Gives `row`, its label cell and the label in it the class `inspector-row-wrapped` while `wrapped`: the label is
/// its text's height over its control and wraps to more lines instead of ending in an ellipsis (inspector.css).
inline void SetInspectorRowWrapped(UIElement& row, UIElement* labelCell, bool wrapped)
{
    static const std::string kWrappedClass = "inspector-row-wrapped";
    constexpr StringId kLabelClassId = "inspector-label"_sid;
    SetInspectorRowClass(row, kWrappedClass, wrapped);
    if (!labelCell)
        return;
    SetInspectorRowClass(*labelCell, kWrappedClass, wrapped);
    for (const auto& child : labelCell->GetChildren())
        if (child->HasClass(kLabelClassId))
            SetInspectorRowClass(*child, kWrappedClass, wrapped);
}

/// An Inspector property row (InspectorUI::AddRow): a label cell, then a value cell. A row too narrow for both side
/// by side wraps its value cell to a line under the label (inspector.css); while it does, the row is wrapped
/// (SetInspectorRowWrapped). Only the wrap decides: the wrapped rules change no width, so the state is stable.
class InspectorRow final : public UIElement
{
public:
    void OnPostLayout() override
    {
        UIElement::OnPostLayout();
        constexpr StringId kLabelCellClassId = "inspector-label-cell"_sid;
        constexpr StringId kValueCellClassId = "inspector-field"_sid;
        UIElement* labelCell = nullptr;
        const UIElement* valueCell = nullptr;
        for (const auto& child : GetChildren())
        {
            if (!labelCell && child->HasClass(kLabelCellClassId))
                labelCell = child.get();
            else if (!valueCell && child->HasClass(kValueCellClassId))
                valueCell = child.get();
        }
        if (!labelCell || !valueCell)
            return;
        const float labelBottom = labelCell->GetLayoutY() + labelCell->GetLayoutHeight();
        const bool wrapped = valueCell->GetLayoutY() > labelCell->GetLayoutY() && valueCell->GetLayoutY() >= labelBottom;
        if (wrapped == m_Wrapped)
            return;
        m_Wrapped = wrapped;
        SetInspectorRowWrapped(*this, labelCell, wrapped);
    }

private:
    bool m_Wrapped = false;
};

} // namespace GameEngine
