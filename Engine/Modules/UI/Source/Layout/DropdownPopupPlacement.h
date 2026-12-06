#pragma once

namespace GameEngine
{
class ScrollView;
class UIElement;
}

namespace GameEngine::UI::Layout
{

// Pre-layout vertical height estimates (layout pixels) for a Dropdown or MaskField popup.
struct DropdownPopupEstimates
{
    // The whole popup with its vertical padding and border.
    float TotalHeight = 0.0f;
    // The popup rows outside the scrolling list (such as MaskField's action rows).
    float FixedSiblingsHeight = 0.0f;
    // Height of one row, also used as the minimum vertical list cap in a tight viewport.
    float EstimatedRowHeight = 0.0f;
};

// Places a Dropdown or MaskField popup against its header and caps `list` to the available room when rows overflow.
// `estimates` (layout pixels) stand in for heights before first layout.
// Each change is applied only when it differs; returns true when a popup or list size bound changed.
bool PlaceDropdownPopup(UIElement& header, UIElement& popup, ScrollView& list,
                        const DropdownPopupEstimates& estimates);

} // namespace GameEngine::UI::Layout
