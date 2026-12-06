#pragma once

#include "Mathematics/Rect.h"
#include "UI/UIElement.h"
#include "UI/ViewOverlay/ViewOverlay.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace GameEngine::Editor
{

class ViewOverlayForms;
class ViewOverlayLayer;

/// Where the editor's view overlays meet the views. A view panel publishes each viewport it
/// builds; the host adds an overlay layer to it (ViewOverlayLayer, styled by
/// UI/controls/ViewOverlay/ViewOverlayLayer.css: a column centered along the viewport's top edge
/// that takes no pointer input) and presents every registered overlay on that layer. An overlay
/// registered after a viewport was published is presented on it at registration.
///
/// The panels know the host, never the overlays; the overlays are registered once at startup
/// (RegisterBuiltInViewOverlays). At each layout the host moves the column's top below every other control the column
/// meets, and puts an element that offers forms (ViewOverlayForms) where it keeps the most parts: in the column, or at
/// the first free place from the top of the view; on a tie, in the column. Main thread only.
class ViewOverlayHost
{
  public:
    static ViewOverlayHost& Get();

    /// Takes `overlay` and presents it on every published viewport.
    void Register(std::unique_ptr<ViewOverlay> overlay);

    /// Adds the overlay layer to `viewport`, which `camera` draws, and presents every overlay on
    /// it. A viewport that already carries its layer is left as it is, so a panel may publish on
    /// every rebind. Returns the layer. The layer stops the release of a press on an overlay, so a
    /// view whose overlays take pointer input captures its own press (the Scene View does).
    UIElement* PublishViewport(ViewOverlayView view, UIElement& viewport, ViewOverlayCamera camera);

    /// Updates every overlay, once per editor frame, before the frame's layout. Only the first layout pass after an
    /// Update tries a wider form, and the passes after it judge the try.
    void Update();

    /// Destroys every overlay and forgets every viewport. The editor calls it before the state
    /// the overlays read goes away; tests call it between cases.
    void Reset();

  private:
    struct PublishedLayer
    {
        ViewOverlayView View = ViewOverlayView::Scene;
        UIElement::WeakRef<UIElement> Layer;
        ViewOverlayCamera Camera;
        std::size_t ChildCount = 0; // the layer's children at the last scan for elements that offer forms
        // The boxes of the viewport's other controls at the last layout, relative to the viewport.
        std::vector<Mathematics::Rect> Obstacles;
        // True from Update until the next layout pass: only that pass tries a candidate that may not fit.
        bool FirstPass = true;
        // True when the last layout left an element that may fit an earlier candidate. Update then asks the layer's
        // relayout: one asked in the layout can be spent by the same frame's late relayout, where no pass tries.
        bool TryPending = false;
    };

    enum class Place : uint8_t
    {
        Column, // in the layer's column
        Free,   // at the first free place from the top of the view
    };

    // One form in one place. The candidates are in the order the host tries them: the forms that keep the most
    // parts first, each group in the column before the free place, the widest form first in each place.
    struct Candidate
    {
        int Form = 0;
        Place Where = Place::Column;

        bool operator==(const Candidate&) const = default;
    };

    // An element that offers forms, the candidate it shows, and what the host learned about the widths.
    struct FittedElement
    {
        UIElement::WeakRef<UIElement> Element;
        ViewOverlayForms* Forms = nullptr; // the element itself, valid while Element is
        UIElement::WeakRef<UIElement> Layer;
        std::vector<Candidate> Candidates;
        // For each candidate, the widest region in pixels at which it is known not to fit; 0 when it has not failed.
        // A form that does not fit a region fails there with every wider form in the same place.
        std::vector<float> Failed;
        std::size_t At = 0; // the candidate shown; Candidates.size() while no candidate fits and the element hides
        uint64_t ContentVersion = 0;
        // The widths of the last layout that kept the candidate, so a layout at rest changes nothing.
        float JudgedColumn = -1.0f;
        float JudgedFree = -1.0f;
        Mathematics::Rect Placed; // at a free place: where the host put it, relative to the viewport
    };

    void ForgetDestroyedLayers();
    void FitLayer(ViewOverlayLayer& layer);
    // Starts fitting `child` of `layer` when it offers forms and is not fitted yet.
    void Track(UIElement& child, UIElement& layer);
    // Lists the element's candidates in the order the host tries them, none failed yet.
    void BuildCandidates(FittedElement& fitted);
    // Builds the candidates again after what the element shows changed, and finds the one shown. The shown form keeps
    // the regions it failed in; every other candidate may fit again.
    void Refit(FittedElement& fitted);
    // `moved` is true when the viewport's other controls moved since the last layout; `firstPass` is true in the
    // first layout pass after an Update.
    void Fit(FittedElement& fitted, const std::vector<Mathematics::Rect>& obstacles, bool moved, bool firstPass);
    // Records that the shown candidate does not fit a region `region` pixels wide, and shows the next candidate that
    // may fit its region: the column `column` pixels wide, or a free place `free` pixels wide.
    void FailShown(FittedElement& fitted, float region, float column, float free);
    // The nearest candidate before the shown one whose region grew past the width at which it failed, so it may fit
    // now; Candidates.size() when none may.
    static std::size_t NearestToTry(const FittedElement& fitted, float column, float free);
    void ShowCandidate(FittedElement& fitted);

    std::vector<std::unique_ptr<ViewOverlay>> m_Overlays;
    std::vector<PublishedLayer> m_Layers;
    std::vector<FittedElement> m_Fitted;
    std::vector<Mathematics::Rect> m_Scratch; // the obstacles of the layout being fitted
};

} // namespace GameEngine::Editor
