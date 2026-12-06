#include "UI/ViewOverlay/ViewOverlayHost.h"

#include "ViewOverlayLayer.h"

#include "Types/StringId.h"
#include "UI/ResolvedStyle.h"
#include "UI/StyleProperties.h"
#include "UI/ViewOverlay/ViewOverlayForms.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr const char* kLayerClass = "view-overlay-layer";
// The host's own classes on an overlay element: placed at a free place out of the column, hidden because no candidate
// fits, or laid out but not drawn until the host judges its candidate.
constexpr const char* kFreeClass = "view-overlay-free";
constexpr StringId kFreeClassId = "view-overlay-free"_sid;
constexpr const char* kUnfitClass = "view-overlay-unfit";
constexpr const char* kUnjudgedClass = "view-overlay-unjudged";
// An element of the viewport that follows the pointer (the hover pill): the overlays do not move out of its way.
constexpr StringId kFollowsPointerClass = "view-overlay-follows-pointer"_sid;
constexpr const char* kLayerStyleAssetPath = "UI/controls/ViewOverlay/ViewOverlayLayer.css";
// The space an overlay keeps from the viewport's edges, and from every other control, in pixels.
constexpr float kEdgeInsetPx = 14.0f;
constexpr float kClearancePx = 8.0f;
// The layout rounds each box to whole pixels, so a form may overrun its region, and a control may sit nearer than its
// insets put it, by this much.
constexpr float kLayoutRoundingPx = 1.0f;
// A candidate that did not fit is tried again only when its region has grown by more than this, in pixels, so a form
// at the edge of fitting does not alternate with the next one.
constexpr float kRetryGrowthPx = 1.0f;
// A position the host gives is applied only when it moves by more than this, in pixels.
constexpr float kMoveThresholdPx = 0.5f;
// A child of the viewport within this many pixels of the viewport's size on both axes is a surface, not a control.
constexpr float kSurfaceSlackPx = 1.0f;

using Mathematics::Rect;

// The width in pixels the layer's column offers: the viewport's width less the layer's left and right insets
// (ViewOverlayLayer.css). The layer itself lays out only as wide as what it holds.
float ColumnWidth(const UIElement& layer)
{
    const UIElement* viewport = layer.GetParent();
    const LayoutInputs& insets = layer.GetResolvedStyle().Layout;
    if (!viewport || !insets.PositionLeft.IsPx() || !insets.PositionRight.IsPx())
        return layer.GetLayoutWidth();
    return std::max(viewport->GetLayoutWidth() - insets.PositionLeft.Value - insets.PositionRight.Value, 0.0f);
}

// The width in pixels a free place offers: the viewport less its edge insets.
float FreeWidth(const UIElement& layer)
{
    const UIElement* viewport = layer.GetParent();
    return viewport ? std::max(viewport->GetLayoutWidth() - 2.0f * kEdgeInsetPx, 0.0f) : 0.0f;
}

// The width in pixels of the region a candidate is judged in: the column's, or a free place's.
float RegionOf(bool inColumn, float column, float free)
{
    return inColumn ? column : free;
}

// True when a candidate that failed in a region `failed` pixels wide may fit its region now, `region` pixels wide.
bool MayFitAgain(float region, float failed)
{
    return region > failed + kRetryGrowthPx;
}

// The height in pixels of what the layer holds in its column, from the layer's top. An element at a free place is
// out of the column and does not count.
float ColumnContentHeight(const UIElement& layer)
{
    float bottom = layer.GetLayoutY();
    for (const auto& child : layer.GetChildren())
    {
        if (!child || child->HasClass(kFreeClassId) ||
            child->GetResolvedStyle().Layout.DisplayMode == DisplayMode::None)
            continue;
        bottom = std::max(bottom, child->GetLayoutY() + child->GetLayoutHeight());
    }
    return bottom - layer.GetLayoutY();
}

Rect BoxOf(const UIElement& element, const UIElement& viewport)
{
    return Rect{element.GetLayoutX() - viewport.GetLayoutX(), element.GetLayoutY() - viewport.GetLayoutY(),
                element.GetLayoutWidth(), element.GetLayoutHeight()};
}

bool IsShown(const UIElement& element)
{
    const ResolvedStyle& style = element.GetResolvedStyle();
    return style.Layout.DisplayMode != DisplayMode::None && style.Visual.Visible && style.Visual.Opacity > 0.0f &&
           !element.HasClass(kFollowsPointerClass);
}

// Adds the box of each shown child of `parent` but the layer. A child that fills the viewport is a surface (an
// outline, the rulers): its own children are the controls it shows (the ruler bands).
void CollectObstacles(const UIElement& parent, const UIElement& viewport, const UIElement& layer,
                      std::vector<Rect>& obstacles)
{
    for (const auto& child : parent.GetChildren())
    {
        if (!child || child.get() == &layer || !IsShown(*child))
            continue;
        const Rect box = BoxOf(*child, viewport);
        const bool surface = box.Width >= viewport.GetLayoutWidth() - kSurfaceSlackPx &&
                             box.Height >= viewport.GetLayoutHeight() - kSurfaceSlackPx;
        if (surface)
            CollectObstacles(*child, viewport, layer, obstacles);
        else if (!box.IsEmpty())
            obstacles.push_back(box);
    }
}

// The first obstacle that `box`, grown by the clearance, meets; null when it meets none. The layout rounds each box
// to whole pixels, so a control may sit up to the rounding nearer than the insets put it.
const Rect* FirstMet(const Rect& box, const std::vector<Rect>& obstacles)
{
    const Rect grown = box.Inflated(kClearancePx - kLayoutRoundingPx);
    for (const Rect& obstacle : obstacles)
    {
        if (grown.Overlaps(obstacle))
            return &obstacle;
    }
    return nullptr;
}

bool HasWidth(const UIElement& element, float width)
{
    const StyleLength& now = element.GetResolvedStyle().Layout.Width;
    return now.IsPx() && std::abs(now.Value - width) <= kMoveThresholdPx;
}

// The box of the shown children of `element`, relative to `viewport`: at a free place the element is as wide as the
// free region, and what it shows lies at its left edge.
Rect ContentOf(const UIElement& element, const UIElement& viewport)
{
    Rect content = BoxOf(element, viewport);
    float right = content.X;
    float bottom = content.Y;
    for (const auto& child : element.GetChildren())
    {
        if (!child || child->GetResolvedStyle().Layout.DisplayMode == DisplayMode::None)
            continue;
        const Rect box = BoxOf(*child, viewport);
        right = std::max(right, box.Right());
        bottom = std::max(bottom, box.Bottom());
    }
    content.Width = right - content.X;
    content.Height = bottom - content.Y;
    return content;
}

// True when `element` lies at the top left of `placed`, relative to its viewport.
bool IsAt(const UIElement& element, const Rect& placed)
{
    const UIElement* layer = element.GetParent();
    const UIElement* viewport = layer ? layer->GetParent() : nullptr;
    if (!viewport)
        return true;
    const Rect box = BoxOf(element, *viewport);
    return std::abs(box.X - placed.X) <= kMoveThresholdPx && std::abs(box.Y - placed.Y) <= kMoveThresholdPx;
}

// True when a box of `size` at `x`, `y` keeps the edge inset inside the view and the clearance from every control.
bool IsFree(float x, float y, const Rect& size, float viewWidth, float viewHeight, const std::vector<Rect>& obstacles)
{
    const Rect box{x, y, size.Width, size.Height};
    return x >= kEdgeInsetPx - kMoveThresholdPx && box.Right() <= viewWidth - kEdgeInsetPx + kMoveThresholdPx &&
           box.Bottom() <= viewHeight - kEdgeInsetPx + kMoveThresholdPx && !FirstMet(box, obstacles);
}

// Lowers `best` to `x` when `x` is further left and the box of `size` there is free.
void KeepLeftmostFree(float x, float y, const Rect& size, float viewWidth, float viewHeight,
                      const std::vector<Rect>& obstacles, float& best)
{
    if (x < best && IsFree(x, y, size, viewWidth, viewHeight, obstacles))
        best = x;
}

// The first free place for a box of `size`, relative to the viewport: the topmost row (from the top inset, and from
// the clearance below each control) that holds the box clear of every control, and in that row the leftmost spot (at
// the edge inset, or the clearance beside a control). False when the view has no such place.
bool FindFreePlace(const Rect& size, float viewWidth, float viewHeight, const std::vector<Rect>& obstacles, Rect& place)
{
    float y = kEdgeInsetPx;
    while (y + size.Height <= viewHeight - kEdgeInsetPx + kMoveThresholdPx)
    {
        float best = viewWidth;
        KeepLeftmostFree(kEdgeInsetPx, y, size, viewWidth, viewHeight, obstacles, best);
        KeepLeftmostFree(viewWidth - kEdgeInsetPx - size.Width, y, size, viewWidth, viewHeight, obstacles, best);
        for (const Rect& obstacle : obstacles)
        {
            KeepLeftmostFree(obstacle.Right() + kClearancePx, y, size, viewWidth, viewHeight, obstacles, best);
            KeepLeftmostFree(obstacle.X - kClearancePx - size.Width, y, size, viewWidth, viewHeight, obstacles, best);
        }
        if (best < viewWidth)
        {
            place = Rect{best, y, size.Width, size.Height};
            return true;
        }
        // The next row: the nearest bottom of a control, plus the clearance, below this one.
        float next = viewHeight;
        for (const Rect& obstacle : obstacles)
        {
            const float below = obstacle.Bottom() + kClearancePx;
            if (below > y && below < next)
                next = below;
        }
        y = next;
    }
    return false;
}

// Applies a layout style that the host set on `element` in the pass that set it: a post-layout pass applies only an
// element marked to cascade again, and a layout style set by code marks layout dirt only. The relayout gives the host
// a later pass to judge the move when the layout has no pass left.
void ApplyInThisPass(UIElement& element)
{
    element.MarkDirty(UIElement::StyleDirty);
    element.RequestRelayout();
}

void SetPosition(UIElement& element, float left, float top)
{
    const LayoutInputs& now = element.GetResolvedStyle().Layout;
    if (now.PositionLeft.IsPx() && std::abs(now.PositionLeft.Value - left) <= kMoveThresholdPx &&
        now.PositionTop.IsPx() && std::abs(now.PositionTop.Value - top) <= kMoveThresholdPx)
        return;
    element.Style().Set(Style::PositionLeft, StyleLength::Px(left)).Set(Style::PositionTop, StyleLength::Px(top));
    ApplyInThisPass(element);
}

UIElement* FindLayer(const UIElement& viewport)
{
    for (const auto& child : viewport.GetChildren())
    {
        if (child && child->HasClass(kLayerClass))
            return child.get();
    }
    return nullptr;
}

// Moves the layer's top to the first row, from the top inset down, where its column and what the column holds clear
// every control (a ruler band, an FPS label at the top, a control the user moved there).
void KeepColumnClear(UIElement& layer, const std::vector<Rect>& obstacles)
{
    const LayoutInputs& insets = layer.GetResolvedStyle().Layout;
    const float left = insets.PositionLeft.IsPx() ? insets.PositionLeft.Value : kEdgeInsetPx;
    Rect column{left, kEdgeInsetPx, ColumnWidth(layer), std::max(ColumnContentHeight(layer), 1.0f)};
    while (const Rect* met = FirstMet(column, obstacles))
        column.Y = met->Bottom() + kClearancePx;
    const float top = insets.PositionTop.IsPx() ? insets.PositionTop.Value : kEdgeInsetPx;
    if (std::abs(top - column.Y) <= kMoveThresholdPx)
        return;
    layer.Style().Set(Style::PositionTop, StyleLength::Px(column.Y));
    ApplyInThisPass(layer);
}
} // namespace

ViewOverlayHost& ViewOverlayHost::Get()
{
    static ViewOverlayHost s_Host;
    return s_Host;
}

void ViewOverlayHost::Register(std::unique_ptr<ViewOverlay> overlay)
{
    if (!overlay)
        return;
    ForgetDestroyedLayers();
    for (const PublishedLayer& published : m_Layers)
    {
        if (UIElement* layer = published.Layer.Get())
            overlay->Present(published.View, *layer, published.Camera);
    }
    m_Overlays.push_back(std::move(overlay));
}

UIElement* ViewOverlayHost::PublishViewport(ViewOverlayView view, UIElement& viewport, ViewOverlayCamera camera)
{
    if (UIElement* existing = FindLayer(viewport))
        return existing;
    ForgetDestroyedLayers();
    auto owned = std::make_unique<ViewOverlayLayer>([this](ViewOverlayLayer& laidOut) { FitLayer(laidOut); });
    owned->AddClass(kLayerClass);
    owned->RequestSubtreeStyleAssetPath(kLayerStyleAssetPath, "editor");
    UIElement* layer = owned.get();
    viewport.AddChild(std::move(owned));
    PublishedLayer published;
    published.View = view;
    published.Layer = UIElement::MakeWeakRef(layer);
    published.Camera = std::move(camera);
    m_Layers.push_back(std::move(published));
    for (const std::unique_ptr<ViewOverlay>& overlay : m_Overlays)
        overlay->Present(view, *layer, m_Layers.back().Camera);
    return layer;
}

void ViewOverlayHost::Update()
{
    for (PublishedLayer& published : m_Layers)
    {
        published.FirstPass = true;
        UIElement* layer = published.Layer.Get();
        if (layer && std::exchange(published.TryPending, false))
            layer->RequestRelayout();
    }
    for (const std::unique_ptr<ViewOverlay>& overlay : m_Overlays)
        overlay->Update();
}

void ViewOverlayHost::Reset()
{
    m_Overlays.clear();
    m_Layers.clear();
    m_Fitted.clear();
}

void ViewOverlayHost::ForgetDestroyedLayers()
{
    std::erase_if(m_Layers, [](const PublishedLayer& published) { return published.Layer.Get() == nullptr; });
}

void ViewOverlayHost::FitLayer(ViewOverlayLayer& layer)
{
    auto published = std::find_if(m_Layers.begin(), m_Layers.end(),
                                  [&layer](const PublishedLayer& entry) { return entry.Layer.Get() == &layer; });
    const UIElement* viewport = layer.GetParent();
    if (published == m_Layers.end() || !viewport)
        return;
    // The elements that offer forms are found again only when the layer's children change.
    if (published->ChildCount != layer.GetChildren().size())
    {
        published->ChildCount = layer.GetChildren().size();
        std::erase_if(m_Fitted, [](const FittedElement& fitted) { return fitted.Element.Get() == nullptr; });
        for (const auto& child : layer.GetChildren())
            Track(*child, layer);
    }
    // At rest the controls have not moved: the scratch list keeps its capacity, so nothing is allocated.
    m_Scratch.clear();
    CollectObstacles(*viewport, *viewport, layer, m_Scratch);
    const bool moved = m_Scratch != published->Obstacles;
    if (moved)
        std::swap(m_Scratch, published->Obstacles);
    KeepColumnClear(layer, published->Obstacles);
    const bool firstPass = std::exchange(published->FirstPass, false);
    const float column = ColumnWidth(layer);
    const float free = FreeWidth(layer);
    bool tryPending = false;
    for (FittedElement& fitted : m_Fitted)
    {
        if (fitted.Layer.Get() != &layer)
            continue;
        Fit(fitted, published->Obstacles, moved, firstPass);
        tryPending = tryPending || NearestToTry(fitted, column, free) < fitted.Candidates.size();
    }
    published->TryPending = tryPending;
}

void ViewOverlayHost::Track(UIElement& child, UIElement& layer)
{
    auto* forms = dynamic_cast<ViewOverlayForms*>(&child);
    if (!forms)
        return;
    const bool known = std::any_of(m_Fitted.begin(), m_Fitted.end(),
                                   [&child](const FittedElement& fitted) { return fitted.Element.Get() == &child; });
    if (known)
        return;
    FittedElement fitted;
    fitted.Element = UIElement::MakeWeakRef(&child);
    fitted.Forms = forms;
    fitted.Layer = UIElement::MakeWeakRef(&layer);
    m_Fitted.push_back(std::move(fitted));
}

void ViewOverlayHost::BuildCandidates(FittedElement& fitted)
{
    // Each group of forms that keep as many parts: the column first, then the free place, the widest form first.
    const int count = fitted.Forms->GetFormCount();
    fitted.Candidates.clear();
    for (int first = 0; first < count;)
    {
        const int parts = fitted.Forms->GetFormParts(first);
        int end = first;
        while (end < count && fitted.Forms->GetFormParts(end) == parts)
            ++end;
        for (int form = first; form < end; ++form)
            fitted.Candidates.push_back({form, Place::Column});
        for (int form = first; form < end; ++form)
        {
            if (fitted.Forms->CanLeaveColumn(form))
                fitted.Candidates.push_back({form, Place::Free});
        }
        first = end;
    }
    fitted.Failed.assign(fitted.Candidates.size(), 0.0f);
}

void ViewOverlayHost::Refit(FittedElement& fitted)
{
    // What the element shows changed: every other form may fit again. The first pass after an Update tries the nearest
    // earlier one, and the passes after it go back before the frame shows when it does not fit. The shown form keeps
    // the regions it failed in, so it stays in its place while it fits there and does not move to its other place.
    const bool shownExists = fitted.At < fitted.Candidates.size();
    const Candidate shown = shownExists ? fitted.Candidates[fitted.At] : Candidate{};
    std::vector<std::pair<Candidate, float>> shownFormFailed;
    for (std::size_t index = 0; shownExists && index < fitted.Candidates.size(); ++index)
    {
        if (fitted.Candidates[index].Form == shown.Form)
            shownFormFailed.emplace_back(fitted.Candidates[index], fitted.Failed[index]);
    }
    BuildCandidates(fitted);
    for (const auto& [candidate, failed] : shownFormFailed)
    {
        const auto kept = std::find(fitted.Candidates.begin(), fitted.Candidates.end(), candidate);
        if (kept != fitted.Candidates.end())
            fitted.Failed[static_cast<std::size_t>(kept - fitted.Candidates.begin())] = failed;
    }
    const auto found = std::find(fitted.Candidates.begin(), fitted.Candidates.end(), shown);
    fitted.At = shownExists ? static_cast<std::size_t>(found - fitted.Candidates.begin()) : fitted.Candidates.size();
    fitted.JudgedColumn = -1.0f;
}

void ViewOverlayHost::Fit(FittedElement& fitted, const std::vector<Rect>& obstacles, bool moved, bool firstPass)
{
    UIElement* element = fitted.Element.Get();
    UIElement* layer = fitted.Layer.Get();
    const UIElement* viewport = layer ? layer->GetParent() : nullptr;
    if (!element || !viewport)
        return;
    const float column = ColumnWidth(*layer);
    const float free = FreeWidth(*layer);
    const int count = fitted.Forms->GetFormCount();
    if (count == 0)
    {
        // The element shows nothing: no form to fit.
        if (!fitted.Candidates.empty())
        {
            fitted.Candidates.clear();
            fitted.Failed.clear();
            fitted.At = 0;
            element->RemoveClass(kUnfitClass);
            element->RemoveClass(kUnjudgedClass);
        }
        return;
    }
    if (fitted.Candidates.empty())
    {
        // A new element: the search starts at the first candidate.
        BuildCandidates(fitted);
        fitted.ContentVersion = fitted.Forms->GetContentVersion();
        fitted.At = 0;
        ShowCandidate(fitted);
        return;
    }
    const uint64_t version = fitted.Forms->GetContentVersion();
    if (version != fitted.ContentVersion)
    {
        fitted.ContentVersion = version;
        Refit(fitted);
    }
    const std::size_t total = fitted.Candidates.size();
    if (moved)
    {
        // The controls moved: a free place may hold a candidate again. The column's width does not depend on them.
        for (std::size_t index = 0; index < total; ++index)
        {
            if (fitted.Candidates[index].Where == Place::Free)
                fitted.Failed[index] = 0.0f;
        }
        fitted.JudgedColumn = -1.0f;
    }

    // Only the first layout pass after an Update tries a candidate before the shown one, so the passes after it judge
    // the try, and go back when it does not fit, before the frame shows.
    if (const std::size_t nearest = NearestToTry(fitted, column, free); firstPass && nearest < total)
    {
        fitted.At = nearest;
        ShowCandidate(fitted);
        return;
    }
    if (fitted.At >= total)
        return; // no candidate fits: hidden until a region grows or the controls move

    // The layout of this pass holds the shown candidate at the current widths: judge it now.
    const Candidate& candidate = fitted.Candidates[fitted.At];
    if (column == fitted.JudgedColumn && free == fitted.JudgedFree)
    {
        // At rest. A free element follows its controls, and the layer's top, which carries it.
        if (candidate.Where == Place::Free && !IsAt(*element, fitted.Placed))
            fitted.JudgedColumn = -1.0f;
        else
            return;
    }
    if (candidate.Where == Place::Free && !HasWidth(*element, free))
    {
        // The free element is as wide as the free region, so what it shows lays out at that width.
        element->Style().Set(Style::Width, StyleLength::Px(free));
        ApplyInThisPass(*element);
        return;
    }
    const float region = RegionOf(candidate.Where == Place::Column, column, free);
    fitted.Forms->SetRegionWidth(region);
    bool fits = region > 0.0f && fitted.Forms->FitsWidth(region + kLayoutRoundingPx);
    Rect place;
    if (fits && candidate.Where == Place::Free)
        fits = FindFreePlace(ContentOf(*element, *viewport), viewport->GetLayoutWidth(), viewport->GetLayoutHeight(),
                             obstacles, place);
    if (!fits)
    {
        FailShown(fitted, region, column, free);
        return;
    }
    if (candidate.Where == Place::Free)
    {
        const Rect origin = BoxOf(*layer, *viewport);
        SetPosition(*element, place.X - origin.X, place.Y - origin.Y);
        fitted.Placed = place;
    }
    fitted.JudgedColumn = column;
    fitted.JudgedFree = free;
    element->RemoveClass(kUnjudgedClass);
}

std::size_t ViewOverlayHost::NearestToTry(const FittedElement& fitted, float column, float free)
{
    const std::size_t total = fitted.Candidates.size();
    for (std::size_t earlier = std::min(fitted.At, total); earlier-- > 0;)
    {
        const bool inColumn = fitted.Candidates[earlier].Where == Place::Column;
        if (MayFitAgain(RegionOf(inColumn, column, free), fitted.Failed[earlier]))
            return earlier;
    }
    return total;
}

void ViewOverlayHost::FailShown(FittedElement& fitted, float region, float column, float free)
{
    // The forms before the shown one are wider, so in its place they do not fit this region either.
    const Place where = fitted.Candidates[fitted.At].Where;
    for (std::size_t index = 0; index <= fitted.At; ++index)
    {
        if (fitted.Candidates[index].Where == where)
            fitted.Failed[index] = std::max(fitted.Failed[index], region);
    }
    // The next candidate that may fit: a candidate that failed in a region as wide as its region now does not.
    const std::size_t total = fitted.Candidates.size();
    do
    {
        ++fitted.At;
    } while (fitted.At < total &&
             !MayFitAgain(RegionOf(fitted.Candidates[fitted.At].Where == Place::Column, column, free),
                          fitted.Failed[fitted.At]));
    ShowCandidate(fitted);
}

void ViewOverlayHost::ShowCandidate(FittedElement& fitted)
{
    UIElement* element = fitted.Element.Get();
    UIElement* layer = fitted.Layer.Get();
    const UIElement* viewport = layer ? layer->GetParent() : nullptr;
    if (!element || !viewport)
        return;
    fitted.JudgedColumn = -1.0f;
    // The layout's passes may end before the candidate is laid out: a relayout lets the host judge it.
    element->RequestRelayout();
    if (fitted.At >= fitted.Candidates.size())
    {
        element->AddClass(kUnfitClass);
        return;
    }
    element->RemoveClass(kUnfitClass);
    // Laid out but not drawn until a pass judges it: a frame that ends first shows nothing of it, not a wrong form.
    element->AddClass(kUnjudgedClass);
    const Candidate& candidate = fitted.Candidates[fitted.At];
    if (candidate.Where == Place::Free)
    {
        element->AddClass(kFreeClass);
        // Back at a free place, the element shows where it last stood until the host judges it there.
        if (!fitted.Placed.IsEmpty())
        {
            const Rect origin = BoxOf(*layer, *viewport);
            element->Style().Set(Style::Width, StyleLength::Px(FreeWidth(*layer)));
            ApplyInThisPass(*element);
            SetPosition(*element, fitted.Placed.X - origin.X, fitted.Placed.Y - origin.Y);
        }
    }
    else if (element->HasClass(kFreeClass))
    {
        // Back in the column: the free place's position and width go with it.
        element->RemoveClass(kFreeClass);
        element->Style().Reset(Style::PositionLeft).Reset(Style::PositionTop).Reset(Style::Width);
    }
    fitted.Forms->ShowForm(candidate.Form);
}

} // namespace GameEngine::Editor
