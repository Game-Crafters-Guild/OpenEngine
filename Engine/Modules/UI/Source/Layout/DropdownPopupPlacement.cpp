#include "DropdownPopupPlacement.h"

#include "Mathematics/Rect.h"
#include "Mathematics/Vector2.h"
#include "UI/Controls/ScrollView.h"
#include "UI/Controls/Scrollbar.h"
#include "UI/Layout/ElementOverrideHelpers.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <cmath>
#include <optional>

namespace GameEngine::UI::Layout
{
namespace
{
constexpr float kPopupEdgeClearance = 2.0f;
// A laid-out width or height bound within this of the cap is the cap.
constexpr float kCapTolerance = 0.5f;

bool SetPxOverrideIfDifferent(UIElement& element, const StyleProp<StyleLength>& prop, float value)
{
    const std::optional<StyleLength> current = element.Style().Get(prop);
    if (current && current->IsPx() && std::abs(current->Value - value) <= kCapTolerance)
        return false;
    element.Style().Set(prop, StyleLength::Px(value));
    return true;
}

bool ResetLengthOverrideIfSet(UIElement& element, const StyleProp<StyleLength>& prop)
{
    if (!element.Style().Get(prop))
        return false;
    element.Style().Reset(prop);
    return true;
}

// During ConvergePostLayout, CommitLayoutRects resets scroll-content subtrees to Yoga base positions while
// ApplyScrollTransforms runs later in FinalizeSolve. Add any unapplied ancestor ScrollView translation
// from UIManager into `element`'s window rect so placement uses the position where the element will paint.
Mathematics::Rect SettledWindowRect(const UIElement& element, const UIManager& manager)
{
    Mathematics::Rect rect = element.GetWindowRect();
    float deltaX = 0.0f;
    float deltaY = 0.0f;
    for (const UIElement* ancestor = element.GetParent(); ancestor; ancestor = ancestor->GetParent())
    {
        const auto* scroll = dynamic_cast<const ScrollView*>(ancestor);
        if (!scroll)
            continue;
        const UIElement* content = scroll->GetViewport();
        if (!content)
            continue;
        bool insideContent = false;
        for (const UIElement* cursor = &element; cursor && cursor != ancestor; cursor = cursor->GetParent())
        {
            if (cursor == content)
            {
                insideContent = true;
                break;
            }
        }
        if (!insideContent)
            continue;
        const Mathematics::Vector2 pending = manager.GetPendingScrollTranslation(*scroll);
        deltaX += pending.x;
        deltaY += pending.y;
    }
    if (deltaX != 0.0f || deltaY != 0.0f)
    {
        const float windowPerLayoutX = element.GetLayoutWidth() > 0.0f ? rect.Width / element.GetLayoutWidth() : 1.0f;
        const float windowPerLayoutY = element.GetLayoutHeight() > 0.0f ? rect.Height / element.GetLayoutHeight() : 1.0f;
        rect.X += deltaX * windowPerLayoutX;
        rect.Y += deltaY * windowPerLayoutY;
    }
    return rect;
}

// The window-space area the popup may open into on the vertical axis: the root's window rect cut down to
// every ancestor that is a ScrollView clip viewport or a dock panel box. Those impose a real limit whatever
// their content; a plain overflow:hidden wrapper sizes to its content and clips nothing, so it does not count.
// The horizontal limit is the window (PlaceHorizontally).
Mathematics::Rect VisibleArea(const UIElement& header, const UIElement& root, const UIManager& manager)
{
    const Mathematics::Rect window = root.GetWindowRect();
    float top = window.Y;
    float bottom = window.Bottom();
    for (UIElement* ancestor = header.GetParent(); ancestor; ancestor = ancestor->GetParent())
    {
        if (!ancestor->HasClass("scroll-viewport") && !ancestor->HasClass("panel"))
            continue;
        const Mathematics::Rect bounds = SettledWindowRect(*ancestor, manager);
        top = std::max(top, bounds.Y);
        bottom = std::min(bottom, bounds.Bottom());
    }
    return Mathematics::Rect::FromEdges(window.X, top, window.Right(), bottom);
}

void SetUpward(UIElement& header, bool upward)
{
    if (upward)
        header.AddClass("open-upward");
    else
        header.RemoveClass("open-upward");
}

// Width (layout pixels) the list's vertical scrollbar takes beside its viewport when visible.
float VerticalScrollbarGutterPx(const ScrollView& list)
{
    const UIElement* bar = list.GetVerticalScrollbar();
    if (!bar)
        return 0.0f;
    float width = bar->GetLayoutWidth();
    float marginX = 0.0f;
    if (bar->GetOwnerManager())
    {
        const auto& layout = bar->GetResolvedStyle().Layout;
        if (width <= 0.0f && layout.Width.IsPx() && layout.Width.Value > 0.0f)
            width = layout.Width.Value;
        if (!layout.MarginIsPercent.Left && !layout.MarginIsAuto.Left)
            marginX += layout.Margin.Left;
        if (!layout.MarginIsPercent.Right && !layout.MarginIsAuto.Right)
            marginX += layout.Margin.Right;
    }
    if (width <= 0.0f)
        width = Scrollbar::kDefaultThicknessPx;
    return width + marginX;
}

// The list hangs from the header's left edge, or from its right edge when that leaves the window; a list wider
// than the room on both sides takes the larger room and its rows end in an ellipsis. The window is the limit, not
// the panel. Lengths are window pixels; `windowPerLayoutX` converts them back for the popup's style.
bool PlaceHorizontally(const Mathematics::Rect& header, const Mathematics::Rect& window, UIElement& popup,
                       float windowPerLayoutX, float desiredWidthWindow)
{
    const float roomFromLeftEdge = std::max(header.Width, window.Right() - kPopupEdgeClearance - header.X);
    const float roomFromRightEdge = std::max(header.Width, header.Right() - (window.X + kPopupEdgeClearance));

    // Before its first layout the popup has no width of its own; it is at least as wide as its header or gutter-widened width.
    const float laidOutWidth = std::max({popup.GetLayoutWidth() * windowPerLayoutX, header.Width, desiredWidthWindow});
    const std::optional<StyleLength> cap = popup.Style().Get(Style::MaxWidth);
    const float capWidth = cap ? cap->Value * windowPerLayoutX : 0.0f;
    // A capped list shows the cap, not its entries' width: it keeps the cap until the room changes.
    const bool capped = cap && laidOutWidth >= capWidth - kCapTolerance;
    const float largerRoom = std::max(roomFromLeftEdge, roomFromRightEdge);

    bool changed = false;
    float width = laidOutWidth;
    bool fromRightEdge = false;
    if (capped && std::abs(largerRoom - capWidth) <= kCapTolerance)
    {
        width = capWidth;
        fromRightEdge = roomFromRightEdge > roomFromLeftEdge;
    }
    else if (capped || laidOutWidth <= roomFromLeftEdge)
    {
        // A capped list whose room changed is measured again at its entries' width on the next pass.
        changed = ResetLengthOverrideIfSet(popup, Style::MaxWidth) || changed;
    }
    else if (laidOutWidth <= roomFromRightEdge)
    {
        changed = ResetLengthOverrideIfSet(popup, Style::MaxWidth) || changed;
        fromRightEdge = true;
    }
    else
    {
        width = largerRoom;
        fromRightEdge = roomFromRightEdge > roomFromLeftEdge;
        changed = SetPxOverrideIfDifferent(popup, Style::MaxWidth, largerRoom / windowPerLayoutX) || changed;
    }

    if (fromRightEdge)
        changed = SetPxOverrideIfDifferent(popup, Style::PositionLeft, (header.Width - width) / windowPerLayoutX) || changed;
    else
        changed = ResetLengthOverrideIfSet(popup, Style::PositionLeft) || changed;
    return changed;
}

// Total laid-out height (including vertical margins) of popup children outside `list`, such as MaskField's action rows.
float MeasuredFixedSiblingsHeight(const UIElement& popup, const ScrollView& list)
{
    float total = 0.0f;
    for (const auto& child : popup.GetChildren())
    {
        if (!child || child.get() == &list)
            continue;
        const auto& layout = child->GetResolvedStyle().Layout;
        if (layout.DisplayMode == DisplayMode::None)
            continue;
        const float height = child->GetLayoutHeight();
        if (height <= 0.0f)
            continue;
        total += height + layout.Margin.Top + layout.Margin.Bottom;
    }
    return total;
}

} // namespace

bool PlaceDropdownPopup(UIElement& header, UIElement& popup, ScrollView& list,
                        const DropdownPopupEstimates& estimates)
{
    UIManager* manager = header.GetOwnerManager();
    UIElement* root = manager ? manager->GetRootElement() : nullptr;
    if (!root)
    {
        SetUpward(header, false);
        bool changed = ResetLengthOverrideIfSet(list, Style::MaxHeight);
        changed = ResetLengthOverrideIfSet(popup, Style::Width) || changed;
        return changed;
    }

    const Mathematics::Rect windowRect = root->GetWindowRect();
    const Mathematics::Rect visible = VisibleArea(header, *root, *manager);
    const Mathematics::Rect rect = SettledWindowRect(header, *manager);
    // The popup lays out against the header and paints in the header's transform, so its lengths reach the
    // window multiplied by the header's scale on each axis, and a window-space offset goes back divided by it.
    const float windowPerLayoutX = header.GetLayoutWidth() > 0.0f ? rect.Width / header.GetLayoutWidth() : 1.0f;
    const float windowPerLayoutY = header.GetLayoutHeight() > 0.0f ? rect.Height / header.GetLayoutHeight() : 1.0f;
    const float roomAbove = std::max(0.0f, rect.Y - visible.Y);
    const float roomBelow = std::max(0.0f, visible.Bottom() - rect.Bottom());

    const float verticalChrome = popup.GetOwnerManager() ? VerticalInsetPx(popup) : 0.0f;
    const float measuredFixedHeight = MeasuredFixedSiblingsHeight(popup, list);
    const float fixedHeight = measuredFixedHeight > 0.0f ? measuredFixedHeight : estimates.FixedSiblingsHeight;
    const UIElement* content = list.GetViewport();
    const float listContentHeight = content ? content->GetLayoutHeight() : 0.0f;
    const float measuredUnboundedHeight =
        listContentHeight > 1.0f ? (fixedHeight + listContentHeight + verticalChrome) : 0.0f;

    // A closed popup has no layout height yet; a capped popup reports its clamped box while scroll-content holds full height.
    const float measuredHeight = popup.GetLayoutHeight() * windowPerLayoutY;
    const float unboundedHeight = std::max(measuredHeight, measuredUnboundedHeight * windowPerLayoutY);
    const float requiredWindowHeight =
        unboundedHeight > 1.0f ? unboundedHeight + kPopupEdgeClearance : estimates.TotalHeight * windowPerLayoutY;
    const bool upward = roomBelow < requiredWindowHeight && roomAbove > roomBelow;
    SetUpward(header, upward);

    // Keep edge clearance off the outer window frame; against an interior clip viewport sit flush so scrolled-off
    // sibling borders behind the popup do not peek through a sliver gap.
    const bool clippedByAncestor = upward ? (visible.Y > windowRect.Y + kCapTolerance)
                                          : (visible.Bottom() < windowRect.Bottom() - kCapTolerance);
    const float edgeClearance = clippedByAncestor ? 0.0f : kPopupEdgeClearance;
    const float roomLayout = std::max(0.0f, (upward ? roomAbove : roomBelow) - edgeClearance) / windowPerLayoutY;
    float gapMargin = 0.0f;
    if (popup.GetOwnerManager())
    {
        const auto& popupLayout = popup.GetResolvedStyle().Layout;
        gapMargin = upward ? popupLayout.Margin.Bottom : popupLayout.Margin.Top;
    }
    const float availablePopupHeight = std::max(0.0f, roomLayout - gapMargin);
    const float requiredLayoutHeight =
        measuredUnboundedHeight > 1.0f ? measuredUnboundedHeight : estimates.TotalHeight;
    // A list at most kPopupEdgeClearance taller than its room keeps its own height: at the window's edge it uses the
    // clearance and stays inside the window, at a panel's edge it passes the edge by that much. A taller list is capped.
    const float edgeAllowance = kPopupEdgeClearance / windowPerLayoutY;
    const bool heightCapped = roomLayout > 1.0f && requiredLayoutHeight > availablePopupHeight + edgeAllowance;

    bool layoutChanged = false;
    if (heightCapped)
    {
        const float minListHeight = std::max(0.0f, estimates.EstimatedRowHeight);
        const float maxListHeight =
            std::max(minListHeight, availablePopupHeight - verticalChrome - fixedHeight);
        layoutChanged = SetPxOverrideIfDifferent(list, Style::MaxHeight, maxListHeight) || layoutChanged;
    }
    else
    {
        layoutChanged = ResetLengthOverrideIfSet(list, Style::MaxHeight) || layoutChanged;
    }

    // A capped fixed-width popup widens by its vertical scrollbar gutter so row text keeps the full header width.
    float desiredWidthWindow = 0.0f;
    if (heightCapped && !popup.HasClass("fit-content") && header.GetLayoutWidth() > 0.0f)
    {
        const float gutter = VerticalScrollbarGutterPx(list);
        if (gutter > 0.0f)
        {
            const float targetWidthLayout = header.GetLayoutWidth() + gutter;
            layoutChanged = SetPxOverrideIfDifferent(popup, Style::Width, targetWidthLayout) || layoutChanged;
            desiredWidthWindow = targetWidthLayout * windowPerLayoutX;
        }
        else
        {
            layoutChanged = ResetLengthOverrideIfSet(popup, Style::Width) || layoutChanged;
        }
    }
    else
    {
        layoutChanged = ResetLengthOverrideIfSet(popup, Style::Width) || layoutChanged;
    }

    layoutChanged = PlaceHorizontally(rect, windowRect, popup, windowPerLayoutX, desiredWidthWindow) || layoutChanged;
    return layoutChanged;
}

} // namespace GameEngine::UI::Layout
