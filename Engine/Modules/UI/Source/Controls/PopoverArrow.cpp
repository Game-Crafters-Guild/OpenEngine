#include "UI/Controls/PopoverArrow.h"

#include "UI/Internal/LayoutAccess.h"
#include "UI/StyleProperties.h"
#include "UI/UIPrimitive.h"

#include <algorithm>
#include <cmath>

namespace GameEngine
{

namespace
{

// Logical px within which the arrow's laid-out box counts as placed.
constexpr float kPlacedTolerancePx = 0.001f;

// The class that turns the arrow's shape to `side` (defaults.css); up has none.
const char* SideClass(UI::ArrowDirection side)
{
    switch (side)
    {
    case UI::ArrowDirection::Down:
        return "popover-arrow-down";
    case UI::ArrowDirection::Left:
        return "popover-arrow-left";
    case UI::ArrowDirection::Right:
        return "popover-arrow-right";
    case UI::ArrowDirection::Up:
    default:
        return nullptr;
    }
}

} // namespace

PopoverArrow::PopoverArrow()
{
    AddClass("popover-arrow");
}

void PopoverArrow::SetSide(UI::ArrowDirection side)
{
    if (m_Side == side)
        return;
    if (const char* previous = SideClass(m_Side))
        RemoveClass(previous);
    m_Side = side;
    if (const char* next = SideClass(m_Side))
        AddClass(next);
}

void PopoverArrow::SetSize(Mathematics::Vector2 size)
{
    m_HasSize = true;
    m_Size = size;
    Style().Set(Style::Width, StyleLength::Px(size.x)).Set(Style::Height, StyleLength::Px(size.y));
}

Mathematics::Vector2 PopoverArrow::BoxSize() const
{
    return m_HasSize ? m_Size : Mathematics::Vector2{GetLayoutWidth(), GetLayoutHeight()};
}

Mathematics::Vector2 PopoverArrow::PointingCorner(const UIElement& popup) const
{
    const Mathematics::Vector2 size = BoxSize();
    const float width = popup.GetLayoutWidth();
    const float height = popup.GetLayoutHeight();
    const bool alongX = m_Side == UI::ArrowDirection::Up || m_Side == UI::ArrowDirection::Down;
    const float along = std::clamp(m_PointAt, 0.0f, std::max(0.0f, alongX ? width : height));
    switch (m_Side)
    {
    case UI::ArrowDirection::Down:
        return {along - size.x * 0.5f, height};
    case UI::ArrowDirection::Left:
        return {-size.x, along - size.y * 0.5f};
    case UI::ArrowDirection::Right:
        return {width, along - size.y * 0.5f};
    case UI::ArrowDirection::Up:
    default:
        return {along - size.x * 0.5f, -size.y};
    }
}

void PopoverArrow::SetOffset(Mathematics::Vector2 offset)
{
    m_Offset = offset;
    Style().Set(Style::PositionLeft, StyleLength::Px(offset.x)).Set(Style::PositionTop, StyleLength::Px(offset.y));
}

void PopoverArrow::PointAt(float along)
{
    m_HasPointAt = true;
    m_PointAt = along;
    Style().Set(Style::Position, PositionType::Absolute);
    const UIElement* popup = GetParent();
    if (!popup)
        return;
    const Mathematics::Vector2 corner = PointingCorner(*popup);
    SetOffset(corner - m_Origin);
    const Mathematics::Vector2 size = BoxSize();
    UILayoutAccess::SetLastLayoutRect(*this, popup->GetLayoutX() + corner.x, popup->GetLayoutY() + corner.y, size.x,
                                      size.y);
}

void PopoverArrow::OnPostLayout()
{
    const UIElement* popup = GetParent();
    if (!m_HasPointAt || !popup)
        return;
    // The layout places an absolute child from the popup's padding box, or from its border box when the
    // child's offsets and size are all set by code: the place it gave the offsets tells which.
    const Mathematics::Vector2 placed{GetLayoutX() - popup->GetLayoutX(), GetLayoutY() - popup->GetLayoutY()};
    m_Origin = placed - m_Offset;
    const Mathematics::Vector2 error = PointingCorner(*popup) - placed;
    if (std::abs(error.x) <= kPlacedTolerancePx && std::abs(error.y) <= kPlacedTolerancePx)
        return;
    SetOffset(m_Offset + error);
}

} // namespace GameEngine
