#include "Inspectors/Vector3Row.h"

#include "Inspectors/InspectorRow.h"
#include "UI/ResolvedStyle.h"

#include <algorithm>

namespace GameEngine
{

namespace
{
// A width of the caption in logical px in a row of `rowWidth`; empty for auto and for a viewport unit.
std::optional<float> ResolveInRow(const StyleLength& length, float rowWidth)
{
    if (length.IsPx())
        return length.Value;
    if (length.IsPercent())
        return length.Value / 100.0f * rowWidth;
    return std::nullopt;
}

float HorizontalFrame(const LayoutInputs& layout)
{
    return layout.Padding.Left + layout.Padding.Right + layout.BorderWidth.Left + layout.BorderWidth.Right;
}
} // namespace

void Vector3Row::OnPostLayout()
{
    UIElement::OnPostLayout();
    if (!m_Caption || !m_FieldCell || !m_Field || !m_WidthToShowEveryShortForm)
        return;
    const float rowWidth = GetLayoutWidth() - HorizontalFrame(GetResolvedStyle().Layout);
    const std::optional<float> fieldNeed = m_WidthToShowEveryShortForm();
    if (rowWidth <= 0.0f || !fieldNeed)
        return;

    const float roomBeside = rowWidth - CaptionWidthBeside(rowWidth) - SpaceAroundFieldBeside();
    const bool stacked = *fieldNeed > roomBeside;
    if (stacked == m_Stacked)
        return;
    m_Stacked = stacked;
    if (stacked)
        AddClass("inspector-row-stacked");
    else
        RemoveClass("inspector-row-stacked");
    // A stacked caption reads as the label of a wrapped row (InspectorRow).
    SetInspectorRowWrapped(*this, m_Caption, stacked);
}

float Vector3Row::CaptionWidthBeside(float rowWidth) const
{
    // The caption's own rule from its current style: the stacked rules change only its flex, so the rule is the same
    // in both states. A basis in px or percent, clamped to the limits; a caption sized by its text keeps its width.
    const LayoutInputs& layout = m_Caption->GetResolvedStyle().Layout;
    const std::optional<float> basis =
        ResolveInRow(layout.FlexBasis.IsAuto() ? layout.Width : layout.FlexBasis, rowWidth);
    if (!basis)
        return m_Caption->GetLayoutWidth();
    float width = *basis;
    if (const std::optional<float> maxWidth = ResolveInRow(layout.MaxWidth, rowWidth))
        width = std::min(width, *maxWidth);
    if (const std::optional<float> minWidth = ResolveInRow(layout.MinWidth, rowWidth))
        width = std::max(width, *minWidth);
    return width;
}

float Vector3Row::SpaceAroundFieldBeside() const
{
    // Beside the caption the row holds the caption's margins, the gap between columns, the cell's margins, padding
    // and border and the field's margins, all from the style.
    const LayoutInputs& caption = m_Caption->GetResolvedStyle().Layout;
    const LayoutInputs& cell = m_FieldCell->GetResolvedStyle().Layout;
    float space = caption.Margin.Left + caption.Margin.Right + GetResolvedStyle().Layout.ColumnGap + cell.Margin.Left +
                  cell.Margin.Right;
    if (m_FieldCell != m_Field)
    {
        const LayoutInputs& field = m_Field->GetResolvedStyle().Layout;
        space += HorizontalFrame(cell) + field.Margin.Left + field.Margin.Right;
    }
    return space;
}

} // namespace GameEngine
