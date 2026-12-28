#pragma once

#include "Mathematics/Vector2.h"
#include "UI/UIElement.h"

#include <cstdint>

namespace GameEngine
{
namespace UI
{
enum class ArrowDirection : uint8_t;
}

// The arrow of a popup: a part of its bubble's joined shape (defaults.css, .popover-arrow), so the
// bubble's fill, border and shadow go round both once. The tip is at the middle of this element's
// far edge on its side; the near edge is the base, on the bubble's outer edge.
class PopoverArrow : public UIElement
{
public:
    PopoverArrow();

    // The direction the tip points: up (the default), down, left or right.
    void SetSide(UI::ArrowDirection side);

    // Gives the arrow box `size` (width, height), logical px, from code: PointAt counts it at once. Without
    // it, the size comes from the arrow's style sheet.
    void SetSize(Mathematics::Vector2 size);

    // Points the tip at `along`, logical px from the popup's left (up, down) or top (left, right) outer
    // edge, with the base on the popup's outer edge of the arrow's side, whatever the popup's border.
    // The tip stays within that edge, so the arrow touches the popup at every popup size. The arrow is
    // at its place from this call: a call after the frame's layout also moves its laid-out box, so the
    // frame paints the arrow there.
    void PointAt(float along);

    void OnPostLayout() override;

private:
    Mathematics::Vector2 BoxSize() const;
    // The top-left corner of the arrow box that points at the place PointAt holds, from the popup's
    // border box, logical px.
    Mathematics::Vector2 PointingCorner(const UIElement& popup) const;
    void SetOffset(Mathematics::Vector2 offset);

    UI::ArrowDirection m_Side{}; // Up
    bool m_HasPointAt = false;
    float m_PointAt = 0.0f;
    bool m_HasSize = false;
    Mathematics::Vector2 m_Size{};
    // Where the layout puts the offsets (0, 0), from the popup's border box: the padding box's corner for
    // a style sheet's absolute child. Each layout corrects it, so the next PointAt is right at once.
    Mathematics::Vector2 m_Origin{};
    // The left and top offsets the style holds, logical px.
    Mathematics::Vector2 m_Offset{};
};

} // namespace GameEngine
