#include "UI/UIManager.h"
#include "UIManager_Internal.h"

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Logger/Logger.h"
#include "Memory/ScratchScope.h"
#include "Platform/SystemMetrics.h"
#include "UI/Controls/Mount.h"
#include "UI/Interaction/DragDrop/DragDropManager.h"
#include "UI/Interaction/TooltipOverlay.h"
#include "UI/HandlerFaultGuard.h"
#include "UI/StyleProperties.h"
#include "UI/UiContext.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/Utf8Helpers.h"
#include "UI/Internal/AttributeAccess.h"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <optional>

using namespace GameEngine;

namespace
{
// Depth budget for ancestor bubble chains: defends event dispatch against
// malformed parent cycles. Far above any legitimate UI tree depth.
constexpr int kMaxBubbleDepth = 2048;

class ScopedInputEventDispatchGuard final
{
public:
    ScopedInputEventDispatchGuard() { UIElement::SetInEventDispatch(true); }
    ~ScopedInputEventDispatchGuard() { UIElement::SetInEventDispatch(false); }

    ScopedInputEventDispatchGuard(const ScopedInputEventDispatchGuard&) = delete;
    ScopedInputEventDispatchGuard& operator=(const ScopedInputEventDispatchGuard&) = delete;
};

// A press or a release on a disabled element, or on one in a disabled container, goes to the first
// ancestor outside it (FirstInputReceiver). Hover and the wheel still reach it. Keys, text and focus
// follow TakesKeyboardInput.
bool ReceivesInput(const UIElement* el)
{
    return el && el->IsEnabledInHierarchy();
}

// False when the resolved style of `element` or of an element on its DFS chain has `display: none`,
// or the element's own visibility is hidden. It reads the styles of the last cascade.
bool IsShownInHierarchy(const UIElement& element)
{
    for (const UIElement* node = &element; node; node = node->GetDfsParent())
    {
        if (node->GetResolvedStyle().Layout.DisplayMode == DisplayMode::None)
            return false;
    }
    return element.GetResolvedStyle().Visual.Visible;
}

// True when code has given `element` a display value that shows it, and the next cascade applies it. Such a value marks
// the layout and not the style.
bool IsShownByCodeAtTheNextCascade(const UIElement& element)
{
    const std::optional<DisplayMode> display = element.Style().Get(Style::Display);
    return element.IsDirty(UIElement::LayoutDirty) && display && *display != DisplayMode::None;
}

// The rule for focus that code sets: TakesKeyboardInput, but a style marked to wait for the next
// cascade counts as shown, so code can show an element and focus it in one step. A running
// transition also sets that mark, so the check after the next cascade judges such focus again.
bool TakesKeyboardInputOrAwaitsCascade(const UIElement& element)
{
    if (!element.IsEnabledInHierarchy())
        return false;
    bool stylesResolved = true;
    for (const UIElement* node = &element; node; node = node->GetDfsParent())
    {
        if (node->IsDirty(UIElement::StyleDirty))
        {
            stylesResolved = false;
        }
        else if (node->GetResolvedStyle().Layout.DisplayMode == DisplayMode::None)
        {
            if (!IsShownByCodeAtTheNextCascade(*node))
                return false;
            stylesResolved = false;
        }
    }
    return !stylesResolved || element.GetResolvedStyle().Visual.Visible;
}

// True when a CSS transform applies anywhere on `el`'s DFS chain. Every bubble
// step of a dispatch lies on that chain, so one walk tells the dispatch
// whether the pointer needs re-expressing per target at all.
bool TransformAppliesAlongChain(const UIElement* el)
{
    for (; el; el = el->GetDfsParent())
    {
        if (!el->GetResolvedStyle().Visual.Transform.IsNone())
            return true;
    }
    return false;
}

// One bubble step: the event's pointer in `currentTarget`'s layout space, so a
// control under a transform compares it with its own layout rect as it would
// anywhere else. An unknown position stays unknown, and so does a point under
// a singular transform, which draws nothing for the point to be on.
void PlacePointerInTargetSpace(UIEvent& ev, const UIElement& currentTarget, const Mathematics::Vector2& window)
{
    if (window.x == UIManager::kMousePositionUnknown && window.y == UIManager::kMousePositionUnknown)
        return;
    Mathematics::Vector2 local;
    if (!currentTarget.WindowToLayout(window, local))
        local = Mathematics::Vector2(UIManager::kMousePositionUnknown, UIManager::kMousePositionUnknown);
    ev.X = local.x;
    ev.Y = local.y;
}

// Where input aimed at `el` is delivered: `el`, or when it is inside a disabled subtree the first
// ancestor on the event's bubble path (GetParent) outside it. Null when there is none.
UIElement* FirstInputReceiver(UIElement* el)
{
    while (el && !ReceivesInput(el))
        el = el->GetParent();
    return el;
}

// A press of the left or the right button closes the open popups that it lands outside of. A press of
// another button passes the popups by.
bool DismissesPopups(int button)
{
    constexpr int kLeftMouseButton = 0;
    constexpr int kRightMouseButton = 1;
    return button == kLeftMouseButton || button == kRightMouseButton;
}

// Where a key or text aimed at `element` is delivered: `element`, or the first ancestor on the
// event's bubble path (GetParent) that takes keyboard input. Null when there is none.
UIElement* FirstKeyReceiver(UIElement* element)
{
    while (element && !TakesKeyboardInput(*element))
        element = element->GetParent();
    return element;
}

bool IsDialog(const UIElement& element)
{
    return element.GetOverlayLayer() == OverlayLayer::BlockingDialog;
}

// The part of the window that Tab stays in: the nearest docked panel or dialog around `focused`, else null for the
// whole window. DockPanel adds the class "panel".
UIElement* FindTabScope(UIElement* focused)
{
    for (UIElement* element = focused; element; element = element->GetParent())
        if (element->HasClass("panel") || IsDialog(*element))
            return element;
    return nullptr;
}

// The open dialog that lies on top: `focusOrder` has the order of the tree, and a later dialog covers an earlier one.
// Null without an open dialog. A dialog without a stop is not found.
UIElement* FindOpenDialog(const std::vector<std::string>& focusOrder, UIElement& root)
{
    for (size_t i = focusOrder.size(); i-- > 0;)
    {
        UIElement* const stop = root.FindById(HashStringId(focusOrder[i]));
        if (!stop || !TakesKeyboardInput(*stop))
            continue;
        for (UIElement* element = stop; element; element = element->GetParent())
            if (IsDialog(*element))
                return element;
    }
    return nullptr;
}

// The index in `order` that Tab moves to from `from` (-1 for none), wrapping at the ends: the first
// entry whose element under `root` takes keyboard input. The cached order can miss a style change,
// so each entry is checked here. -1 when no entry qualifies.
int NextTabTarget(const std::vector<std::string>& order, int from, bool backwards, UIElement& root)
{
    const int count = static_cast<int>(order.size());
    int index = from;
    for (int step = 0; step < count; ++step)
    {
        if (backwards)
            index = (index <= 0) ? count - 1 : index - 1;
        else
            index = (index + 1) % count;
        const UIElement* candidate = root.FindById(HashStringId(order[static_cast<size_t>(index)]));
        if (candidate && TakesKeyboardInput(*candidate))
            return index;
    }
    return -1;
}
} // namespace

bool GameEngine::TakesKeyboardInput(const UIElement& element)
{
    return element.IsEnabledInHierarchy() && IsShownInHierarchy(element);
}

void UIManager::OnMouseMove(float x, float y)
{
    UI::UiContextScope uiScope(m_Dispatcher.get(), m_Scheduler.get());
    // Avoid treating redundant cursor-pos callbacks (same position) as "input".
    // Some platforms/drivers can emit cursor callbacks even when the cursor
    // hasn't moved, which would defeat UIManager::Update's input-only fast paths
    // and force an expensive BuildYoga on otherwise idle frames.
    if (x == m_MouseX && y == m_MouseY)
    {
        return;
    }
    m_MouseX = x;
    m_MouseY = y;
    m_MouseMoved = true;
}

void UIManager::OnCursorEnter(bool entered)
{
    UI::UiContextScope uiScope(m_Dispatcher.get(), m_Scheduler.get());
    if (!entered)
    {
        // When the cursor leaves the window, GLFW may stop delivering cursor-pos
        // callbacks. Force the cursor position to a sentinel outside the UI so
        // hover-dependent widgets (e.g., popovers) can reliably close.
        //
        // However, when a mouse capture is active (scrollbar drag, splitter
        // resize, etc.), preserve the last known cursor position. The sentinel
        // (-1,-1) would produce an incorrect delta for the captured element and
        // can cause the drag to jump or stall. Cursor-pos callbacks typically
        // continue via OS-level capture (SetCapture on Windows), so the position
        // will be updated on subsequent frames.
        if (!m_MouseCaptured)
        {
            m_MouseX = kMousePositionUnknown;
            m_MouseY = kMousePositionUnknown;
        }
        m_MouseMoved = true;

        // IMPORTANT:
        // Do NOT clear m_Hovered here. We want the next Update() to observe
        // prevHover != newHover and dispatch proper MouseLeave events for the
        // old hover chain. Clearing here would lose that information.
        //
        // Note: we intentionally do NOT clear capture here; captured drags should
        // remain active until mouse-up is received.
    }
}

UIElement* UIManager::ResolveButtonTarget() const
{
    // Capture outranks the pointer for release and cancel. A holder that left
    // the tree resolves to null so the gesture does not leak to a bystander.
    if (m_MouseCaptured)
        return ResolveCaptureHolder();
    return PointerTargetForDispatch();
}

UIElement* UIManager::PointerTargetForDispatch() const
{
    if (!IsMousePositionKnown())
        return nullptr;
    // m_MouseMoved is raised by any pointer motion, and by a tree mutation under
    // a stationary cursor, and is cleared only once hover has been resolved for
    // the position that is current now. So while it is low the resolved hover
    // already IS the hit test for this position and repeating the walk buys
    // nothing; while it is high the cached hover is a frame behind, and the walk
    // is what makes a press land where the cursor actually is. Resolved by
    // instance id rather than through m_Hovered so a tree rebuild cannot hand
    // back a stale pointer.
    if (!m_MouseMoved)
        return m_HoveredInstanceId != 0 ? FindElementByInstanceId(m_HoveredInstanceId) : nullptr;
    return FindPointerTargetAt(m_MouseX, m_MouseY);
}

UIManager::PointerPressRoute UIManager::RoutePointerPress(UIElement* pointerTarget, int button) const
{
    // Capture outranks the pointer, as on the release edge. A holder that left the tree is not found
    // by its id: its capture ends at the next update, and the press goes by the pointer until then.
    UIElement* const holder = ResolveCaptureHolder();
    PointerPressRoute route;
    route.Target = holder ? holder : pointerTarget;
    if (DismissesPopups(button) && PressLandsOutsideOpenPopups(route.Target))
    {
        route.Swallowed = true;
        return route;
    }
    // A press on a disabled subtree goes to the first ancestor outside it (FirstInputReceiver), so
    // nothing in it arms, captures or starts a drag. A capture holder receives the press as it is.
    route.Receiver = holder ? holder : FirstInputReceiver(route.Target);
    return route;
}

void UIManager::MarkPseudoStateForSyncTransition(uint64_t activeBeforeInstanceId,
                                                 const std::string& focusIdBefore)
{
    UIElement* root = GetRootElement();
    if (!root)
        return;

    if (m_StyleAnalysis.Active.AffectsLayout || m_StyleAnalysis.Active.AffectsPaint)
    {
        /* Dispatch can rebuild whole subtrees (a handler that clears a panel),
           so the before-element is carried as an instance id and re-resolved
           here — the same stale-pointer rule PointerTargetForDispatch states.
           A destroyed element resolves to null: gone means no dirty to mark. */
        UIElement* activeBefore =
            activeBeforeInstanceId != 0 ? FindElementByInstanceId(activeBeforeInstanceId) : nullptr;
        UIElement* activeNow = m_MouseDown ? ActiveTarget() : nullptr;
        if (activeNow != activeBefore)
        {
            unsigned flags = UIElement::StyleDirty | UIElement::VisualDirty;
            if (m_StyleAnalysis.Active.AffectsLayout)
                flags |= UIElement::LayoutDirty;
            if (activeBefore)
                activeBefore->MarkDirty(flags);
            if (activeNow)
                activeNow->MarkDirty(flags);
        }
    }

    if (m_FocusId == focusIdBefore)
        return;
    // Whole subtree, for the reason the Tab path states: the styled :focus node
    // is often a descendant of the focusable element, and StyleDirty on the
    // ancestor alone does not re-resolve its children.
    constexpr unsigned kFocusFlags = UIElement::StyleDirty | UIElement::VisualDirty;
    if (!focusIdBefore.empty())
    {
        if (UIElement* prevEl = root->FindById(HashStringId(focusIdBefore)))
            prevEl->MarkDirtySubtree(kFocusFlags);
    }
    if (!m_FocusId.empty())
    {
        if (UIElement* newEl = root->FindById(HashStringId(m_FocusId)))
            newEl->MarkDirtySubtree(kFocusFlags);
    }
}

void UIManager::CountPress(int button)
{
    constexpr float kDoubleClickTolerancePx = 8.0f;
    const auto now = std::chrono::steady_clock::now();
    const bool isNextOfRow = button == m_LastPress.Button &&
                             now - m_LastPress.Time < Platform::GetDoubleClickInterval() &&
                             std::abs(m_MouseX - m_LastPress.X) <= kDoubleClickTolerancePx &&
                             std::abs(m_MouseY - m_LastPress.Y) <= kDoubleClickTolerancePx;
    m_LastPress = {.Time = now, .X = m_MouseX, .Y = m_MouseY, .Button = button,
                   .ClickCount = isNextOfRow ? m_LastPress.ClickCount + 1 : 1};
}

bool UIManager::OnMouseButton(int button, bool down)
{
    UI::UiContextScope uiScope(m_Dispatcher.get(), m_Scheduler.get());
    // Accept any mouse button. Dispatched here, at the callback, so both edges
    // of a click that completes inside one frame interval are delivered in
    // platform order — there is no sampling boundary left for a transition to
    // be lost at.
    // A press belongs to the button that began it. The latch records that
    // button, and only its release ends the press and carries it. Another
    // button's press or release while the press is held raises nothing.
    const bool isEdge = down ? !m_MouseDown : (m_MouseDown && button == m_MouseButton);
    // A press starts a gesture of its own, which never inherits the lock or the
    // Escape cancel an earlier drag asked for, even when the same element
    // captures again before the next Update tells the host.
    if (down && isEdge)
    {
        m_PointerLockCaptureInstanceId = 0;
        m_EscapeCancelCaptureInstanceId = 0;
    }
    // Another button's press during a locked drag cancels the drag; it starts
    // nothing of its own, and its release, like the held button's, finds no
    // press to end.
    if (down && !isEdge && IsCapturedPointerLocked())
    {
        CancelPress(PointerCancelCause::OtherButton);
        return true;
    }

    UIElement* const activeBeforeEl = m_MouseDown ? ActiveTarget() : nullptr;
    const uint64_t activeBefore = activeBeforeEl ? activeBeforeEl->GetInstanceId() : 0;
    m_FocusIdBeforeButtonDispatch = m_FocusId;

    if (!isEdge)
        return false;
    if (down)
        CountPress(button);
    m_MouseButton = button;
    m_MouseDown = down;
    m_ButtonEdgeSinceLastUpdate = true;

    // Handlers post work (inspector rebuilds, popup dismissals) instead of
    // mutating the tree underneath the dispatch; DispatchBubbleEvent runs that
    // deferred work before it returns, so the tree is settled here.
    const bool consumed = down ? DispatchMouseButtonPress() : DispatchMouseButtonRelease();

    MarkPseudoStateForSyncTransition(activeBefore, m_FocusIdBeforeButtonDispatch);

    return consumed;
}

bool UIManager::DispatchMouseButtonPress()
{
    // Any pointer press takes priority over hover help. Dismiss at the input
    // boundary so every tooltip kind follows the same rule, even when the
    // target does not open a context menu.
    DismissActiveTooltip();

    UIElement* const pointerTarget = PointerTargetForDispatch();
    UIElement* const pressedFocusTarget = pointerTarget ? pointerTarget->ResolveFocusTarget() : nullptr;
    m_PressFocusId = pressedFocusTarget && pressedFocusTarget->IsFocusable() ? EnsureElementId(pressedFocusTarget)
                                                                            : std::string{};
    const PointerPressRoute route = RoutePointerPress(pointerTarget, m_MouseButton);

    if (DismissesPopups(m_MouseButton))
    {
        DismissPopupsForOutsidePress(route.Target);
        if (route.Swallowed)
        {
            // Consume the outside click that dismissed the popup, and capture
            // the rest of this press so controls underneath the closing popup
            // cannot reinterpret it as a drag.
            m_FocusViaKeyboard = false;
            m_FocusId.clear();
            if (UIElement* root = GetRootElement())
                CaptureMouse(root);
            return true;
        }
    }

    // Middle-mouse — notify the tooltip overlay for immediate show, when the
    // host has enabled that option.
    constexpr int kMiddleMouseButton = 2;
    if (m_MouseButton == kMiddleMouseButton && m_TooltipOverlay && m_TooltipConfigProvider &&
        m_TooltipConfigProvider().MiddleMouseShow)
    {
        m_TooltipOverlay->OnMiddleMousePressed(pointerTarget);
    }

    // Reset the explicit-focus tracker before dispatch; SetFocusById sets it
    // when a handler claims focus (e.g. ListView calling FocusElement via
    // PostSafeAction). If that happens, the post-dispatch auto-assignment below
    // defers to the handler's choice instead of overwriting it.
    m_FocusExplicitSetDuringDispatch = false;

    bool treeMutated = false;
    const uint64_t treeGenBefore = m_TreeStructureGeneration.load(std::memory_order_relaxed);
    // DispatchBubbleEvent, not a bare bubble: accepting a handler's capture
    // request is part of dispatching a press, and it is what every drag,
    // slider and scrollbar gesture is built on.
    const bool consumed =
        route.Receiver ? DispatchBubbleEvent(route.Receiver, kEventMouseDown, m_MouseButton, /*bubble=*/true,
                                             treeMutated, treeGenBefore)
                       : false;

    m_FocusViaKeyboard = false;
    // If the press started a captured interaction (drag, slider, etc.), defer
    // focus until mouse-up so focus-driven layout does not invalidate capture
    // before move.
    if (!treeMutated && !m_FocusExplicitSetDuringDispatch && !m_MouseCaptured)
    {
        // A disabled or hidden control takes no focus from a press, as it takes
        // none from Tab: pressing one leaves the caret nowhere rather than parking
        // it on a control that refuses every key it is then sent.
        UIElement* focusTarget = pointerTarget ? pointerTarget->ResolveFocusTarget() : nullptr;
        if (focusTarget && focusTarget->IsFocusable() && TakesKeyboardInput(*focusTarget))
        {
            EnsureElementId(focusTarget);
            m_FocusId = focusTarget->GetId();
        }
        else
        {
            m_FocusId.clear();
        }
    }

    return consumed;
}

bool UIManager::DispatchMouseButtonRelease()
{
    const bool hadCapture = m_MouseCaptured;
    const uint64_t captureInstanceForFocus = hadCapture ? m_CaptureInstanceId : 0;
    UIElement* const captureHolder = ResolveCaptureHolder();

    // A gesture whose capturer was disabled mid-drag (it or a container of it) ends as a cancel,
    // not a release (ReceivesInput): it lets go cleanly and completes nothing, no click and no drop.
    if (captureHolder && !ReceivesInput(captureHolder))
    {
        CancelPress(PointerCancelCause::CapturerDisabled);
        return true;
    }

    UIElement* const pointerTarget = hadCapture ? nullptr : PointerTargetForDispatch();
    UIElement* upTarget = hadCapture ? captureHolder : FirstInputReceiver(pointerTarget);

    bool treeMutated = false;
    const uint64_t treeGenBefore = m_TreeStructureGeneration.load(std::memory_order_relaxed);
    // Same tracker as the press half: a handler that claims focus during this
    // release (a toolbar button whose click opens a dialog and focuses its
    // field) keeps it, and the auto-assignment below stays out of the way.
    m_FocusExplicitSetDuringDispatch = false;
    const bool consumed =
        upTarget ? DispatchBubbleEvent(upTarget, kEventMouseUp, m_MouseButton, /*bubble=*/true, treeMutated,
                                       treeGenBefore)
                 : false;

    // Commit any active drag/drop session on mouse up (after the UI event bubbles).
    if (m_DragDrop && m_DragDrop->IsDragging())
    {
        m_DragDrop->CommitDrop(m_Modifiers.Mask());
    }

    m_MouseCaptured = false;
    m_CaptureInstanceId = 0;
    m_CaptureId.clear();
    if (hadCapture)
    {
        // Retarget hover to the element under the pointer after capture ends,
        // even if the pointer stays still.
        m_MouseMoved = true;
    }

    if (treeMutated || m_TreeStructureGeneration.load(std::memory_order_relaxed) != treeGenBefore)
        return consumed;

    UIElement* const capturedForFocus =
        (captureHolder && captureInstanceForFocus != 0) ? FindElementByInstanceId(captureInstanceForFocus) : nullptr;

    bool preserveFocus = false;
    if (hadCapture && !m_FocusId.empty())
    {
        if (capturedForFocus)
            preserveFocus = capturedForFocus->IsFocusTargetForId(m_FocusId);
    }
    if (preserveFocus)
        return consumed;
    if (m_FocusExplicitSetDuringDispatch)
        return consumed;

    // A captured press deferred its focus assignment to this release (see the
    // press half). Only the capture's focus target can take it, so a drag that
    // ends outside the control (text drag-selection past the field edge) still
    // focuses it, and a non-focusable capture (scrollbar thumb, splitter, the
    // root holding a swallowed press) ends without touching focus, whatever
    // lies under the pointer by now. An uncaptured release focuses the pointer
    // target when the press was on it too: a drag can end over another field, and
    // a dialog that the press opened can lie under the pointer now.
    UIElement* released = nullptr;
    if (hadCapture)
    {
        released = capturedForFocus;
        if (released && !(released->ResolveFocusTarget() && released->ResolveFocusTarget()->IsFocusable()))
            released = nullptr;
    }
    if (!released && !hadCapture)
        released = pointerTarget;
    UIElement* focusTarget = released ? released->ResolveFocusTarget() : nullptr;
    const bool wasPressed = hadCapture || (released && released->IsFocusTargetForId(m_PressFocusId));
    if (focusTarget && wasPressed && focusTarget->IsFocusable() && TakesKeyboardInput(*focusTarget))
    {
        EnsureElementId(focusTarget);
        m_FocusId = focusTarget->GetId();
    }
    // Do not clear focus when the release target is not focusable (e.g. modal
    // backdrop). Mouse-down on the same non-focusable element already cleared
    // focus; clearing again on mouse-up would steal focus from a control that
    // gained it during this gesture (e.g. SearchDialog::Show sets focus, then
    // release over the backdrop would wipe it).

    return consumed;
}

void UIManager::CancelPress(PointerCancelCause cause)
{
    UI::UiContextScope uiScope(m_Dispatcher.get(), m_Scheduler.get());
    if (!m_MouseDown && !m_MouseCaptured)
        return;

    // Same target rule as the release edge: capture outranks the pointer.
    UIElement* target = ResolveButtonTarget();

    UIElement* const activeBeforeEl = m_MouseDown ? ActiveTarget() : nullptr;
    const uint64_t activeBefore = activeBeforeEl ? activeBeforeEl->GetInstanceId() : 0;
    // Disarm before dispatch, so a handler that queries the manager mid-cancel
    // sees a gesture that is already over.
    m_MouseDown = false;
    // The cancel is itself a transition: the frame still owes an :active
    // re-cascade and a hover re-evaluation for it.
    m_ButtonEdgeSinceLastUpdate = true;

    if (target)
    {
        bool treeMutated = false;
        const uint64_t treeGenBefore = m_TreeStructureGeneration.load(std::memory_order_relaxed);
        DispatchBubbleEvent(target, kEventMouseCancel, m_MouseButton, /*bubble=*/true, treeMutated,
                            treeGenBefore, cause);
    }

    // An abandoned drag is cancelled, never committed: the drop position is exactly the
    // thing the pointer took with it.
    if (m_DragDrop && m_DragDrop->IsDragging())
        m_DragDrop->CancelDrag();

    // Cleared after dispatch so a handler cannot re-capture into a dead gesture.
    m_MouseCaptured = false;
    m_CaptureInstanceId = 0;
    m_CaptureId.clear();
    // Retarget hover from scratch once a pointer is fed again.
    m_MouseMoved = true;

    // Focus is untouched by a cancel — only the :active half has anything to do.
    MarkPseudoStateForSyncTransition(activeBefore, m_FocusId);
}

bool UIManager::BubbleEventFrom(UIElement* target, UIEvent& ev)
{
    if (!target)
        return false;

    // Snapshot the chain by instanceId: a handler can rebuild the tree while we
    // are walking it, and raw parent pointers would dangle. The depth budget and
    // the repeat check also defend against malformed parent cycles.
    Memory::ScratchScope scratch;
    std::pmr::vector<std::uint64_t> bubbleIds{&scratch.Resource()};
    bubbleIds.reserve(16);
    {
        UIElement* pBuild = target;
        int depth = 0;
        while (pBuild && depth++ < kMaxBubbleDepth)
        {
            const std::uint64_t iid = pBuild->GetInstanceId();
            if (iid == 0)
                break;
            if (!bubbleIds.empty() && std::find(bubbleIds.begin(), bubbleIds.end(), iid) != bubbleIds.end())
                break;
            bubbleIds.push_back(iid);
            pBuild = pBuild->GetParent();
        }
    }

    ev.Target = target;
    const Mathematics::Vector2 window(ev.X, ev.Y);
    const bool transformed = TransformAppliesAlongChain(target);
    ev.WindowX = window.x;
    ev.WindowY = window.y;
    for (const std::uint64_t iid : bubbleIds)
    {
        UIElement* p = FindElementByInstanceId(iid);
        if (!p)
            continue;
        ev.CurrentTarget = p;
        if (transformed)
            PlacePointerInTargetSpace(ev, *p, window);
        p->DispatchEvent(ev);
        if (ev.Handled)
            break;
    }
    ev.X = window.x;
    ev.Y = window.y;
    return ev.Handled;
}

bool UIManager::DispatchInputEvent(UIEvent& ev, bool allowHoveredFallback)
{
    UIElement* root = GetRootElement();
    UIElement* focusedEl = (root && !m_FocusId.empty()) ? root->FindById(HashStringId(m_FocusId)) : nullptr;
    UIElement* hoveredEl =
        (allowHoveredFallback && m_HoveredInstanceId != 0) ? FindElementByInstanceId(m_HoveredInstanceId) : nullptr;
    // Keys and text go to the first element of the bubble path that takes keyboard input
    // (FirstKeyReceiver), so a panel's own keys keep working over a disabled or hidden control.
    // Focus that code set since the last cascade uses that focus rule until the cascade.
    const bool focusAwaitsCascade =
        m_FocusSetBeforeCascade && focusedEl && TakesKeyboardInputOrAwaitsCascade(*focusedEl);
    if (!focusAwaitsCascade)
        focusedEl = FirstKeyReceiver(focusedEl);
    hoveredEl = FirstKeyReceiver(hoveredEl);

    bool handled = false;
    {
        ScopedInputEventDispatchGuard dispatchGuard;
        handled = BubbleEventFrom(focusedEl ? focusedEl : hoveredEl, ev);

        // Focus answered first and declined. A hovered element is the other
        // thing the user is aiming this key at, so it gets its turn — this is
        // what keeps a viewport shortcut firing while an unrelated control
        // holds focus.
        if (!handled && focusedEl && hoveredEl && hoveredEl != focusedEl)
        {
            ev.Handled = false;
            handled = BubbleEventFrom(hoveredEl, ev);
        }
    }

    // Handlers post work (inspector rebuilds, popup dismissals) instead of
    // mutating the tree underneath the dispatch. Run it now that we have left.
    if (m_Scheduler)
        m_Scheduler->ProcessDue();
    if (m_Dispatcher)
        m_Dispatcher->Drain();
    return handled;
}

bool UIManager::OnChar(unsigned int codepoint)
{
    UI::UiContextScope uiScope(m_Dispatcher.get(), m_Scheduler.get());
    if (!Utf8::IsTextInputCodepoint(codepoint))
        return false;
    if (m_FocusId.empty())
        return false;
    // Some systems send Enter as a character too. The one of a repeat that OnKey dropped goes with it.
    const bool isLineBreak = codepoint == '\n' || codepoint == '\r';
    if (isLineBreak && m_HeldActivationKey.HasDroppedRepeat && !FocusTakesHeldActivationKey())
        return m_HeldActivationKey.IsConsumed;

    m_KeyInputSinceLastUpdate = true;

    UIEvent ev{};
    ev.Id = kEventTextInput;
    ev.X = m_MouseX;
    ev.Y = m_MouseY;
    ev.Codepoint = codepoint;
    // Text follows focus, never the pointer: a character belongs to whatever is
    // being typed into, not to whatever the cursor happens to rest over.
    return DispatchInputEvent(ev, /*allowHoveredFallback=*/false);
}

bool UIManager::FocusTakesHeldActivationKey() const
{
    UIElement* root = GetRootElement();
    if (!root || m_FocusId.empty() || m_FocusId != m_HeldActivationKey.FocusId)
        return false;
    for (const UIElement* element = root->FindById(HashStringId(m_FocusId)); element; element = element->GetParent())
    {
        if (element->TakesHeldActivationKey())
            return true;
    }
    return false;
}

bool UIManager::OnKey(const Platform::KeyStroke& stroke, int action, int mods)
{
    UI::UiContextScope uiScope(m_Dispatcher.get(), m_Scheduler.get());
    // Key action constants (GLFW-compatible values)
    constexpr int kActionRelease = 0; // GLFW_RELEASE
    constexpr int kActionPress   = 1; // GLFW_PRESS
    constexpr int kActionRepeat  = 2; // GLFW_REPEAT

    const bool isPress = (action == kActionPress);
    const bool isRelease = (action == kActionRelease);
    const bool isRepeat = (action == kActionRepeat);

    // Optional diagnostics: log each key event with where it landed and whether
    // anything consumed it. Enable with GE_UI_KEYEVENT_LOG=1.
    static const bool s_KeyLog = []() -> bool
    {
        const char* e = std::getenv("GE_UI_KEYEVENT_LOG");
        return (e && e[0] == '1');
    }();
    static int s_KeyLogBudget = 128;

    const int key = m_HeardKeys.Hear(stroke, action, mods);
    m_Modifiers.ApplyKeyEvent(key, isRelease, mods);

    // Escape cancels a locked drag, or a capture that asked for it, before
    // anything else hears the key, so it neither reaches a focused control nor
    // the shortcuts behind the UI.
    if (isPress && key == Input::kKeyCode_Escape && (IsCapturedPointerLocked() || IsCaptureCancelledByEscape()))
    {
        CancelPress(PointerCancelCause::Escape);
        return true;
    }

    bool consumed = false;

    // The UI's diagnostic hotkeys are opt-in (GE_UI_DEBUG_KEYS=1), because a
    // bare function key belongs to whatever is running: claiming F4-F12 here
    // withholds them from the playing game and from every application behind
    // the UI, and does it silently. Read once per manager at construction.
    const bool debugHotkey = m_DebugKeysEnabled && isPress && Input::IsFunctionKey(key);

    // Debug toggle: F4 toggles text debug overlay and requests a one-shot dump (press only)
    if (debugHotkey && key == Input::kKeyCode_F4)
    {
        m_TextDebugOverlayEnabled = !m_TextDebugOverlayEnabled;
        Logger::Log::Info("[UI] Text debug overlay {}", m_TextDebugOverlayEnabled ? "ON" : "OFF");
        m_TextDebugDumpRequested = true; // write a snapshot this frame
        return true;                     // do not forward to focused field or input system
    }

    // Text clip/scissor debug toggles (press only)
    if (debugHotkey && key == Input::kKeyCode_F5)
    {
        m_TextDebugDisableElementScissor = !m_TextDebugDisableElementScissor;
        Logger::Log::Info("[UI] Text element scissor {}", m_TextDebugDisableElementScissor ? "DISABLED (clip-stack only)" : "ENABLED");
        return true;
    }
    if (debugHotkey && key == Input::kKeyCode_F6)
    {
        m_TextDebugDisableClipStack = !m_TextDebugDisableClipStack;
        Logger::Log::Info("[UI] Text clip-stack scissor {}", m_TextDebugDisableClipStack ? "DISABLED" : "ENABLED");
        return true;
    }
    if (debugHotkey && key == Input::kKeyCode_F7)
    {
        // Cycle debug expansion: 0 -> 1 -> 2 -> 4 -> 0
        int next = 0;
        if (m_TextDebugExpandScissorPx == 0) next = 1;
        else if (m_TextDebugExpandScissorPx == 1) next = 2;
        else if (m_TextDebugExpandScissorPx == 2) next = 4;
        else next = 0;
        m_TextDebugExpandScissorPx = next;
        Logger::Log::Info("[UI] Text scissor expand {}", m_TextDebugExpandScissorPx);
        return true;
    }
    if (debugHotkey && key == Input::kKeyCode_F8)
    {
        m_TextDebugDumpRequested = true;
        Logger::Log::Info("[UI] Text debug dump requested (UI_TextDebug.txt)");
        return true;
    }

    // UI Update profiling toggles (press only)
    if (debugHotkey && key == Input::kKeyCode_F9)
    {
        const bool next = !IsUpdateProfilingEnabled();
        SetUpdateProfilingEnabled(next);
        Logger::Log::Info("[UI] Update profiling {}", next ? "ON" : "OFF");
        // When enabling, print a one-shot summary after a few frames collect.
        if (next)
            RequestUpdateProfilingDump();
        return true;
    }
    if (debugHotkey && key == Input::kKeyCode_F10)
    {
        RequestUpdateProfilingDump();
        Logger::Log::Info("[UI] Update profiling dump requested");
        return true;
    }

// Export current UI layout + resolved styles to disk, for diagnosing flex
// sizing, background gaps, and scrollbars. This one keeps a compile-time guard
// on top of the env gate because DebugExportLayoutAndStyles itself only exists
// in debug builds.
#if defined(_DEBUG)
    if (debugHotkey && key == Input::kKeyCode_F11)
    {
        std::error_code ec;
        const std::filesystem::path outDir = std::filesystem::current_path(ec) / "UI_DebugExport";
        if (!ec)
        {
            std::filesystem::create_directories(outDir, ec);
        }

        if (ec)
        {
            Logger::Log::Warning("[UI] Failed to create UI_DebugExport directory ({})", ec.message());
            return true;
        }

        const bool ok = DebugExportLayoutAndStyles(outDir.string());
        Logger::Log::Info("[UI] DebugExportLayoutAndStyles {} -> {}", ok ? "OK" : "FAILED", outDir.string());
        return true;
    }
#endif

    // Debug capture toggle: start/stop per-frame UI capture to JSONL.
    if (debugHotkey && key == Input::kKeyCode_F12)
    {
        ToggleDebugCapture();
        return true;
    }

    // Layout diagnostics hotkeys removed (trim debug).

    // Tab navigation across focusable elements (text fields, buttons). Fires on
    // press and on OS key-repeat so holding Tab keeps advancing focus.
    if ((isPress || isRepeat) && key == Input::kKeyCode_Tab)
    {
        if (m_FocusOrder.empty())
        {
            // Focus order is normally rebuilt during UIManager::Update(). However, hosts/tests may
            // call Tab before an interactive update occurs (or after a large tree swap). Build a
            // best-effort focus order from the current live tree using resolved styles.
            if (UIElement* root = GetRootElement())
            {
                struct Candidate
                {
                    std::string id;
                    int tabIndex = 0;
                    size_t domOrder = 0;
                };
                std::vector<Candidate> candidates;
                candidates.reserve(64);

                std::vector<UIElement*> stack;
                stack.reserve(128);
                stack.push_back(root);
                size_t dom = 0;
                while (!stack.empty())
                {
                    UIElement* el = stack.back();
                    stack.pop_back();
                    if (!el)
                        continue;
                    ++dom;

                    const ResolvedStyle& st = el->GetResolvedStyle();
                    if (!st.Visual.Visible || st.Layout.DisplayMode == DisplayMode::None)
                    {
                        // Skip subtree if explicitly not displayed; mirrors Update() focus collection.
                        continue;
                    }
                    if (!el->IsEnabled())
                    {
                        // Skip subtree: a disabled container disables its contents.
                        continue;
                    }
                    if (el->IsFocusable())
                    {
                        int tabIndex = el->GetTabIndex();
                        if (tabIndex >= 0)
                        {
                            std::string id = el->GetId();
                            if (!id.empty())
                                candidates.push_back({id, tabIndex, dom});
                        }
                    }

                    // DFS: push children in reverse so the first child is visited first.
                    const auto& ch = el->GetChildren();
                    for (size_t i = ch.size(); i-- > 0;)
                        if (ch[i])
                            stack.push_back(ch[i].get());
                    if (auto* m = dynamic_cast<Mount*>(el))
                        if (UIElement* tgt = m->GetTarget())
                            stack.push_back(tgt);
                }

                std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b)
                                 {
                                     const auto rankA = (a.tabIndex > 0) ? 0 : 1;
                                     const auto rankB = (b.tabIndex > 0) ? 0 : 1;
                                     if (rankA != rankB) return rankA < rankB;
                                     if (rankA == 0 && a.tabIndex != b.tabIndex) return a.tabIndex < b.tabIndex;
                                     return a.domOrder < b.domOrder;
                                 });
                m_FocusOrder.clear();
                for (const auto& c : candidates)
                    m_FocusOrder.push_back(c.id);
            }
        }
        if (m_FocusOrder.empty())
            return false;
        m_FocusViaKeyboard = true;

        // Tab cycles within the panel or the dialog that currently holds focus, wrapping at the
        // ends, instead of walking every focusable in the window. Without this,
        // tabbing past the last inspector field would continue into other panels
        // rather than returning to the first field, and past the last button of a dialog
        // into what the dialog blocks. A press on the text of a dialog leaves no element with the
        // focus; Tab then starts in the dialog that lies on top.
        UIElement* root = GetRootElement();
        UIElement* focusedEl = (root && !m_FocusId.empty()) ? root->FindById(HashStringId(m_FocusId)) : nullptr;
        UIElement* scope = focusedEl || !root ? FindTabScope(focusedEl) : FindOpenDialog(m_FocusOrder, *root);
        const bool isInDialog = scope && IsDialog(*scope);

        std::vector<std::string> scopedOrder;
        if (scope && root)
        {
            auto isWithin = [](UIElement* el, UIElement* ancestor) -> bool
            {
                for (UIElement* p = el; p; p = p->GetParent())
                    if (p == ancestor)
                        return true;
                return false;
            };
            for (const std::string& id : m_FocusOrder)
            {
                UIElement* e = root->FindById(HashStringId(id));
                // The dialog itself can have the focus, so that its keys work, but it is no stop of Tab.
                if (e && isWithin(e, scope) && !(isInDialog && e == scope))
                    scopedOrder.push_back(id);
            }
        }
        // Tab does not leave a dialog that has no stop.
        const std::vector<std::string>& order = scopedOrder.empty() && !isInDialog ? m_FocusOrder : scopedOrder;

        // find current index within the active order
        int currentIndex = -1;
        for (size_t i = 0; i < order.size(); ++i)
            if (order[i] == m_FocusId)
            {
                currentIndex = static_cast<int>(i);
                break;
            }
        const bool backwards = (mods & Input::kModShift) != 0;
        const int targetIndex = root ? NextTabTarget(order, currentIndex, backwards, *root) : -1;
        if (targetIndex < 0)
            return true;
        const std::string prevFocusId = m_FocusId;
        m_FocusId = order[static_cast<size_t>(targetIndex)];
        // OnKey runs before Update snapshots focus (ctx.focusIdForYoga), so the
        // DispatchEvents pass that repaints :focus / :focus-visible on mouse and
        // programmatic focus changes sees no diff for Tab and the focus outline
        // would not follow. Re-cascade the outgoing and incoming elements here so
        // the outline tracks Tab immediately. We mark the whole subtree because
        // the styled :focus node is often a descendant of the focusable element
        // (e.g. a FloatField's inner .float-field-input), and StyleDirty on the
        // ancestor alone does not re-resolve its children.
        if (root)
        {
            if (!prevFocusId.empty())
                if (UIElement* prevEl = root->FindById(HashStringId(prevFocusId)))
                    prevEl->MarkDirtySubtree(UIElement::StyleDirty | UIElement::VisualDirty);
            if (UIElement* newEl = root->FindById(HashStringId(m_FocusId)))
                newEl->MarkDirtySubtree(UIElement::StyleDirty | UIElement::VisualDirty);
        }
        return true;
    }

    // Ignore unknown keys: nothing can handle them meaningfully and some
    // IME/platform paths generate noisy UNKNOWN events.
    constexpr int kKeyCode_Unknown = -1; // GLFW_KEY_UNKNOWN
    if (key == kKeyCode_Unknown)
        return false;

    if (!isPress && !isRelease && !isRepeat)
        return false;

    const bool isActivation = Input::IsActivationKey(key);
    if (isActivation && isRepeat && !FocusTakesHeldActivationKey())
    {
        const bool hasPress = m_HeldActivationKey.Key == key;
        m_HeldActivationKey.HasDroppedRepeat |= hasPress;
        return hasPress && m_HeldActivationKey.IsConsumed;
    }
    if (isActivation && isPress)
        m_HeldActivationKey = {.Key = key, .FocusId = m_FocusId};
    else if (isRelease && key == m_HeldActivationKey.Key)
        m_HeldActivationKey = {};

    m_KeyInputSinceLastUpdate = true;

    // Keyboard input dismisses hover help, the same as a pointer press and the
    // same as every native tooltip (Win32 cancels a tooltip on relayed key
    // input; Chrome hides the title tooltip on keydown). Non-consuming: the key
    // still reaches its handlers below, which is also what makes hover content
    // dismissible without moving the pointer (WCAG 2.1 SC 1.4.13).
    if (isPress || isRepeat)
        DismissActiveTooltip();

    UIEvent ev{};
    ev.Id = isRelease ? kEventKeyUp : kEventKeyDown; // repeats are presses for navigation
    ev.X = m_MouseX;
    ev.Y = m_MouseY;
    ev.Key = key;
    ev.PrintedKey = stroke.Printed;
    ev.Mods = mods;
    ev.Platform = m_Platform;

    // A focus move a key handler makes is keyboard focus (SetFocusById), as Tab's is.
    const bool outerKeyDispatch = m_DispatchingKey;
    m_DispatchingKey = true;
    consumed = DispatchInputEvent(ev, m_KeyHoverFallbackEnabled);
    m_DispatchingKey = outerKeyDispatch;

    // Escape closes the topmost open popup — but only once bubbling has declined
    // it, so a control inside the popup (a search field clearing its query
    // first) keeps priority. Opening a popup takes no focus, so this is also the
    // ordinary path for one raised by a toolbar click the pointer has since left.
    if (!consumed && !isRelease && key == Input::kKeyCode_Escape)
        consumed = DismissTopmostPopup();
    if (isActivation && isPress)
        m_HeldActivationKey.IsConsumed = consumed;

    if (s_KeyLog && s_KeyLogBudget-- > 0)
    {
        const char* act = isRelease ? "RELEASE" : (isRepeat ? "REPEAT" : "PRESS");
        const std::string hoverTagStr = m_Hovered ? UIAttributeAccess::GetDebugTypeName(*m_Hovered) : std::string();
        const char* hoverTag = m_Hovered ? hoverTagStr.c_str() : "<null>";
        const char* hoverId = "<null>";
        if (m_Hovered)
            hoverId = m_Hovered->GetId().empty() ? "<no-id>" : m_Hovered->GetId().c_str();
        Logger::Log::Warning(
            "[UI KeyEvent] key={} action={} mods=0x{} consumed={} focus='{}' hovered(tag='{}' id='{}')",
            key,
            act,
            mods,
            consumed ? 1 : 0,
            m_FocusId.empty() ? "<none>" : m_FocusId.c_str(),
            hoverTag,
            hoverId);
    }

    // The dispatch chain's own answer is the whole answer: an element that acted
    // stops the key here, and anything nobody acted on routes on to the
    // application's registered shortcuts. A control must therefore consume only
    // the chords it implements — over-consumption here is a stolen accelerator,
    // not a missing exemption.
    return consumed;
}

void UIManager::ClearFocus()
{
    m_FocusId.clear();
}

int UIManager::GetModifierKeys() const
{
    return m_Modifiers.Mask();
}

void UIManager::ResetModifierKeys()
{
    m_Modifiers.Reset();
}

void UIManager::ReconcileModifierKeys(int liveMods)
{
    m_Modifiers.ApplyLiveMask(liveMods);
}

void UIManager::SetFocusById(const std::string& id)
{
    // A disabled or hidden element takes no focus (TakesKeyboardInputOrAwaitsCascade): the request
    // leaves focus where it was. An id that does not resolve yet is kept. The check after the next
    // cascade judges the focus again.
    if (!id.empty() && GetRootElement())
    {
        if (const UIElement* element = GetRootElement()->FindById(HashStringId(id));
            element && !TakesKeyboardInputOrAwaitsCascade(*element))
            return;
    }
    m_FocusId = id;
    m_FocusSetBeforeCascade = !id.empty();
    m_FocusExplicitSetDuringDispatch = true;
    // Made while a key is dispatched, the move answers that key: :focus-visible draws, as after
    // Tab. A press clears the origin again after its own dispatch.
    if (m_DispatchingKey)
        m_FocusViaKeyboard = true;
    // Mark style dirty so :focus pseudo-class updates on the target element.
    if (!id.empty() && GetRootElement())
    {
        if (UIElement* element = GetRootElement()->FindById(HashStringId(id)))
            element->MarkDirty(UIElement::StyleDirty | UIElement::VisualDirty);
    }
}

void UIManager::FocusElement(UIElement* el)
{
    if (!el)
        return;
    SetFocusById(EnsureElementId(el));
}

bool UIManager::OnScroll(float xoffset, float yoffset)
{
    // Bind TLS UiContext so any UI calls within scroll handlers route to this manager.
    UI::UiContextScope uiScope(m_Dispatcher.get(), m_Scheduler.get());
    (void)xoffset;

    // Scrolling moves the content the tooltip is anchored to, so the hover help
    // stops describing what is under the pointer. Browsers hide it here too.
    DismissActiveTooltip();

    // Convert wheel deltas into pixel scroll amounts and route through UI.Scroll.
    // Default wheel scrolls vertically; Shift+wheel scrolls horizontally.
    const float k = 30.0f; // pixels per wheel step
    float dx = 0.0f, dy = 0.0f;
    if (m_Modifiers.Shift() && !m_Modifiers.PrimaryModifier())
    {
        // Shift+wheel: horizontal scroll using the vertical delta.
        dx = -yoffset * k;
    }
    else
    {
        // Default (including primary modifier): vertical scroll only.
        dy = -yoffset * k;
    }

    if (dx == 0.0f && dy == 0.0f)
        return false;

    UIElement* target = nullptr;
    if (m_HoveredInstanceId != 0)
    {
        target = FindElementByInstanceId(m_HoveredInstanceId);
    }
    // With nothing under the pointer, follow focus: a keyboard-focused text field
    // inside a ScrollView still scrolls, and bubbling finds the scrollable
    // ancestor without UIManager naming ScrollView. Then the first focusable
    // element in tab order, for a flow that has focused nothing yet. A game
    // surface turns both off (SetScrollFocusFallbackEnabled): its HUD passes the
    // pointer through to the world, so a tick with nothing hovered is the game's.
    if (m_ScrollFocusFallbackEnabled)
    {
        if (!target && !m_FocusId.empty())
        {
            if (UIElement* root = GetRootElement())
            {
                target = root->FindById(HashStringId(m_FocusId));
            }
        }
        if (!target && m_FocusId.empty() && !m_FocusOrder.empty())
        {
            if (UIElement* root = GetRootElement())
            {
                target = root->FindById(HashStringId(m_FocusOrder[0]));
            }
        }
    }
    if (!target)
        return false;
    UIEvent ev{};
    ev.Id = kEventScroll;
    ev.X = m_MouseX;
    ev.Y = m_MouseY;
    ev.ScrollX = dx;
    ev.ScrollY = dy;
    ev.Mods = m_Modifiers.Mask();
    ev.Target = target;

    // Snapshot bubble chain by instanceId to avoid UAF if handlers rebuild the UI.
    Memory::ScratchScope scratch;
    std::pmr::vector<std::uint64_t> bubbleIds{&scratch.Resource()};
    bubbleIds.reserve(16);
    {
        UIElement* pBuild = target;
        int depth = 0;
        while (pBuild && depth++ < kMaxBubbleDepth)
        {
            const std::uint64_t iid = pBuild->GetInstanceId();
            if (iid == 0)
                break;
            if (!bubbleIds.empty() && std::find(bubbleIds.begin(), bubbleIds.end(), iid) != bubbleIds.end())
                break;
            bubbleIds.push_back(iid);
            pBuild = pBuild->GetParent();
        }
    }

    {
        ScopedInputEventDispatchGuard dispatchGuard;
        const Mathematics::Vector2 window(ev.X, ev.Y);
        const bool transformed = TransformAppliesAlongChain(target);
        ev.WindowX = window.x;
        ev.WindowY = window.y;
        for (size_t di = 0; di < bubbleIds.size() && di < static_cast<size_t>(kMaxBubbleDepth); ++di)
        {
            UIElement* p = FindElementByInstanceId(bubbleIds[di]);
            if (!p)
                continue;
            ev.CurrentTarget = p;
            if (transformed)
                PlacePointerInTargetSpace(ev, *p, window);
            p->DispatchEvent(ev);
            if (ev.Handled)
                break;
        }
        if (bubbleIds.size() >= static_cast<size_t>(kMaxBubbleDepth) && !ev.Handled)
        {
            Logger::Log::Warning("UI: ancestor depth limit reached during scroll event bubbling");
        }
    }
    // Treat scroll as input for Update() fast-path gating.
    // ScrollView applies scrolling via retained "positions-only" patching during Update().
    // If Update() early-outs (no input/no dirty), scroll translations won't be applied until
    // some later mouse/key event, which looks like "scroll only updates on mouse-up".
    if (ev.Handled)
        m_ScrollWheelMoved = true;
    return ev.Handled;
}

// ---------------------------------------------------------------------------
// DispatchBubbleEvent (extracted from Update lambda)
// ---------------------------------------------------------------------------

bool UIManager::DispatchBubbleEvent(UIElement* target, EventId id, int button,
                                    bool bubble, bool& treeMutated,
                                    uint64_t treeGenBefore, PointerCancelCause cancelCause)
{
    if (!target)
        return false;
    UIEvent ev;
    ev.Id = id;
    ev.CancelCause = cancelCause;
    ev.X = m_MouseX;
    ev.Y = m_MouseY;
    if (id == kEventMouseCancel)
    {
        // No release position exists — the pointer is off the surface, while m_MouseX/Y
        // still hold wherever it was last seen, which is typically inside the armed
        // control. Anything that reads a position off this event must not find one.
        ev.X = kMousePositionUnknown;
        ev.Y = kMousePositionUnknown;
    }
    ev.Button = button;
    ev.ButtonDown = m_MouseDown;
    ev.ClickCount = m_LastPress.ClickCount;
    ev.Target = target;
    ev.Mods = m_Modifiers.Mask();
    // Snapshot a stable bubble chain by instanceId so UI tree mutations during dispatch
    // (e.g., inspector rebuilding controls) can't produce use-after-free.
    //
    // This also defends against malformed parent cycles by enforcing a depth budget.
    Memory::ScratchScope scratch;
    std::pmr::vector<std::uint64_t> bubbleIds{&scratch.Resource()};
    bubbleIds.reserve(16);
    {
        UIElement* pBuild = target;
        int depth = 0;
        while (pBuild && depth++ < kMaxBubbleDepth)
        {
            const std::uint64_t iid = pBuild->GetInstanceId();
            if (iid == 0)
                break;
            // Cycle guard: if we see the same id twice, stop.
            if (!bubbleIds.empty() && std::find(bubbleIds.begin(), bubbleIds.end(), iid) != bubbleIds.end())
                break;
            bubbleIds.push_back(iid);
            if (!bubble)
                break;
            pBuild = pBuild->GetParent();
        }
    }

    const std::uint64_t faultsBefore = UI::Detail::HandlerFaultCount();
    {
        // The guard lowers the depth when a handler throws; a raised depth makes every later
        // RemoveChild defer.
        ScopedInputEventDispatchGuard dispatchGuard;
        const Mathematics::Vector2 window(ev.X, ev.Y);
        const bool transformed = TransformAppliesAlongChain(target);
        ev.WindowX = window.x;
        ev.WindowY = window.y;
        for (size_t di = 0; di < bubbleIds.size() && di < static_cast<size_t>(kMaxBubbleDepth); ++di)
        {
            UIElement* p = FindElementByInstanceId(bubbleIds[di]);
            if (!p)
                continue;
            ev.CurrentTarget = p;
            if (transformed)
                PlacePointerInTargetSpace(ev, *p, window);
            p->DispatchEvent(ev);
            if (ev.Handled)
            {
                break;
            } // handled: terminate cleanly to avoid false depth-limit warning
        }
        if (bubble && bubbleIds.size() >= static_cast<size_t>(kMaxBubbleDepth) && !ev.Handled)
        {
            Logger::Log::Warning("UI: ancestor depth limit reached during event bubbling");
        }
    }
    // Snapshot the requested-capture element's identity BEFORE running the deferred actions below.
    // Those actions (e.g. an inspector rebuild posted from a dropdown commit) can destroy that
    // element, so ev.captureRequested must not be dereferenced afterwards — we re-resolve it by
    // instanceId and only ever touch the validated pointer.
    const uint64_t captureReqInstanceId =
        ev.CaptureRequested ? ev.CaptureRequested->GetInstanceId() : 0;
    // Execute scheduled and deferred actions posted during dispatch after leaving event-dispatch.
    // Detect structural mutations via UIManager's tree-generation counter rather than guessing
    // based on "pending count" (many actions only mark dirty and do not change the tree).
    // A due UI timer is a handler of its own, so its fault does not end this press.
    std::uint64_t timerFaults = 0;
    if (m_Scheduler)
    {
        const std::uint64_t faultsBeforeTimers = UI::Detail::HandlerFaultCount();
        m_Scheduler->ProcessDue();
        timerFaults = UI::Detail::HandlerFaultCount() - faultsBeforeTimers;
    }
    if (m_Dispatcher)
    {
        m_Dispatcher->Drain();
    }
    if (!treeMutated) { if (m_TreeStructureGeneration.load(std::memory_order_relaxed) != treeGenBefore) treeMutated = true; }
    // A handler that threw in this dispatch or in a posted action ends the press: the capture it
    // asked for is refused, a held capture and a drag session are released, and the event counts
    // as handled. A cancel that faults ends here too, or CancelPress would dispatch it again.
    if (UI::Detail::HandlerFaultCount() - faultsBefore != timerFaults)
    {
        if (id != kEventMouseCancel)
            CancelPress(PointerCancelCause::HandlerFailed);
        return true;
    }
    // Accept capture — but only if the requesting element survived the deferred actions above.
    // Prefer storing the pointer (re-resolved by id) to work across Mount portals.
    // A press whose requester did not survive (a dropdown item whose commit rebuilt the
    // inspector) still owns the rest of its gesture: the root holds it, so the release reaches
    // no control and, as a non-focusable capture, moves no focus (DispatchMouseButtonRelease).
    if (captureReqInstanceId != 0 && !m_MouseCaptured)
    {
        UIElement* cap = FindElementByInstanceId(captureReqInstanceId);
        if (cap)
        {
            CaptureMouse(cap);
        }
        else if (id == kEventMouseDown)
        {
            if (UIElement* root = GetRootElement())
                CaptureMouse(root);
        }
    }
    return ev.Handled;
}
