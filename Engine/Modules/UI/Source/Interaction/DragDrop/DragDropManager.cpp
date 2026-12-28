#include "UI/Interaction/DragDrop/DragDropManager.h"

#include "UI/HandlerFaultGuard.h"

#include <typeinfo>

namespace GameEngine::UI::Interaction
{
namespace
{
constexpr std::string_view kDropTargetBoundary = "drop target";
}

void DragDropManager::BeginDrag(DragPayload payload, DragSessionContext ctx)
{
    CancelDrag();
    if (!payload.IsValid())
        return;
    m_Dragging = true;
    m_CommitRequested = false;
    m_Payload = std::move(payload);
    m_Ctx = ctx;
    m_AutoScrollTargetEl = {};
}

IDropTarget* DragDropManager::CurrentTarget() const
{
    return dynamic_cast<IDropTarget*>(m_CurrentTargetEl.Get());
}

void DragDropManager::RequestCommit()
{
    m_CommitRequested = m_Dragging;
}

void DragDropManager::CancelDrag()
{
    if (!m_Dragging)
        return;
    ClearPreview();
    ResetSession();
    // Note: m_Ctx.OnDragEnded is intentionally NOT fired here. CancelDrag is also used by the
    // cross-window drag router to transfer a session between windows (latch + per-window handoff),
    // which would fire it prematurely. The session owner fires OnDragEnded once at the true end.
}

void DragDropManager::ResetSession()
{
    m_CurrentTargetEl = {};
    m_CurrentHit = {};
    m_CurrentFeedback = {};
    m_CurrentMods = 0;
    m_AutoScrollTargetEl = {};
    m_Dragging = false;
    m_CommitRequested = false;
    m_Payload = {};
    m_Ctx = {};
}

void DragDropManager::ClearPreview()
{
    if (IDropTarget* target = CurrentTarget())
    {
        DropPreviewState s{};
        s.Visible = false;
        UI::InvokeHandlerGuarded(UI::HandlerSite{.Boundary = kDropTargetBoundary, .Type = &typeid(*target)},
                                 [target, &s] { target->SetDropPreview(s); });
    }
    m_CurrentTargetEl = {};
    m_CurrentHit = {};
    m_CurrentFeedback = {};
    m_CurrentMods = 0;
}

void DragDropManager::UpdateHover(GameEngine::UIElement* hoveredLeaf, float mouseX, float mouseY, int mods)
{
    m_LastHoverMouseX = mouseX;
    m_LastHoverMouseY = mouseY;

    if (!m_Dragging)
        return;
    // A target that throws leaves its preview in an unknown state, so the session ends without
    // another call to it.
    UI::HandlerSite site{.Boundary = kDropTargetBoundary};
    if (!UI::InvokeHandlerGuarded(site, [&] { ResolveHover(hoveredLeaf, mouseX, mouseY, mods, site); }))
        ResetSession();
}

void DragDropManager::ResolveHover(GameEngine::UIElement* hoveredLeaf, float mouseX, float mouseY, int mods,
                                   UI::HandlerSite& site)
{
    m_CurrentMods = mods;

    // Find the nearest ancestor that implements IDropTarget.
    UIElement* p = hoveredLeaf;
    UIElement* bestEl = nullptr;
    DropHit bestHit{};
    DropFeedback bestFeedback{};

    while (p)
    {
        // Only consider targets that accept this payload type.
        if (auto* dt = dynamic_cast<IDropTarget*>(p))
        {
            site.Type = &typeid(*dt);
            if (dt->AcceptsPayload(m_Payload.TypeId))
            {
                DropHit hit{};
                if (dt->HitTestDropTarget(mouseX, mouseY, hit))
                {
                    DropRequest req{};
                    req.payload = m_Payload;
                    req.hit = hit;
                    req.mods = mods;
                    DropFeedback fb = dt->CanDrop(req);
                    bestEl = p;
                    bestHit = hit;
                    bestFeedback = std::move(fb);
                    break; // nearest ancestor wins
                }
            }
        }
        p = p->GetParent();
    }

    const bool changed = (bestEl != m_CurrentTargetEl.Get()) ||
                         (bestHit.TargetId != m_CurrentHit.TargetId) ||
                         (bestHit.Location != m_CurrentHit.Location) ||
                         (bestFeedback.Allowed != m_CurrentFeedback.Allowed) ||
                         (bestFeedback.SuppressGhost != m_CurrentFeedback.SuppressGhost) ||
                         (bestFeedback.Reason != m_CurrentFeedback.Reason) ||
                         (bestFeedback.CssClass != m_CurrentFeedback.CssClass);

    // Even if the target didn't change, allow the active target to auto-scroll
    // while dragging (e.g. list/grid views near top/bottom edges).
    StepAutoScroll(bestEl, mouseX, mouseY, site);

    if (!changed)
    {
        // The same item can move under the pointer (a scroll), so its span stays current.
        m_CurrentHit = bestHit;
        // Allow targets to "tick" hover behaviors while the hit stays stable
        // (e.g., TreeView auto-expand-on-hover during dragging).
        // Also tick for empty-space targets (e.g. scene view placement follows the pointer).
        if (IDropTarget* target = CurrentTarget(); target && m_CurrentFeedback.Allowed)
        {
            const bool tickItem =
                (m_CurrentHit.Location == DropLocation::OnItem && m_CurrentHit.TargetId != 0);
            const bool tickEmpty = (m_CurrentHit.Location == DropLocation::OnEmptySpace);
            if (tickItem || tickEmpty)
            {
                DropPreviewState s{};
                s.Visible = true;
                s.Allowed = true;
                s.Hit = m_CurrentHit;
                s.CssClass = m_CurrentFeedback.CssClass;
                site.Type = &typeid(*target);
                target->SetDropPreview(s);
            }
        }
        return;
    }

    // Clear prior preview.
    IDropTarget* const priorTarget = CurrentTarget();
    m_CurrentTargetEl = UIElement::MakeWeakRef(bestEl);
    if (priorTarget)
    {
        DropPreviewState s{};
        s.Visible = false;
        site.Type = &typeid(*priorTarget);
        priorTarget->SetDropPreview(s);
    }

    m_CurrentHit = bestHit;
    m_CurrentFeedback = bestFeedback;

    // Apply new preview.
    if (IDropTarget* target = CurrentTarget())
    {
        DropPreviewState s{};
        s.Visible = true;
        s.Allowed = m_CurrentFeedback.Allowed;
        s.Hit = m_CurrentHit;
        s.CssClass = m_CurrentFeedback.CssClass;
        site.Type = &typeid(*target);
        target->SetDropPreview(s);
    }
}

void DragDropManager::StepAutoScroll(GameEngine::UIElement* target, float mouseX, float mouseY, UI::HandlerSite& site)
{
    auto* autoScroll = dynamic_cast<IDragAutoScrollTarget*>(target);
    if (!autoScroll)
    {
        m_AutoScrollTargetEl = {};
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const std::chrono::duration<float> elapsed =
        target == m_AutoScrollTargetEl.Get() ? now - m_LastAutoScrollStep : std::chrono::duration<float>::zero();
    m_AutoScrollTargetEl = UIElement::MakeWeakRef(target);
    m_LastAutoScrollStep = now;
    site.Type = &typeid(*autoScroll);
    autoScroll->AutoScrollDuringDrag({mouseX, mouseY}, elapsed);
}

void DragDropManager::CommitDrop(int mods)
{
    if (!m_Dragging)
        return;

    // The drop often changes the edited model, and a panel that rebuilds for it destroys the target
    // inside PerformDrop. The session is over by then, so nothing calls the target after the drop.
    IDropTarget* target = CurrentTarget();
    const DropHit hit = m_CurrentHit;
    DragPayload payload = m_Payload; // snapshot before we clear state
    // The target may be destroyed by PerformDrop, so a report names its class, read before the calls.
    const UI::HandlerSite site{.Boundary = kDropTargetBoundary, .Type = target ? &typeid(*target) : nullptr};

    // Clear the visual preview on the target while it's still alive,
    // since after PerformDrop runs we have no guarantee it remains.
    bool targetHealthy = true;
    if (target)
    {
        DropPreviewState s{};
        s.Visible = false;
        targetHealthy = UI::InvokeHandlerGuarded(site, [target, &s] { target->SetDropPreview(s); });
    }

    // Tear down the drag session BEFORE running the drop callback so a
    // PerformDrop that triggers BeginDrag() (e.g. a chained drag-out)
    // sees a clean slate and can install its new session safely. Without
    // this, the new BeginDrag's CancelDrag would clobber the new
    // session's state because m_Dragging would still be true from this
    // outer drop. It also leaves no half-cleared state when a target throws.
    ResetSession();

    // A target that threw above gets no drop.
    if (!target || !targetHealthy)
        return;
    // Note: target / targetEl may be destroyed by PerformDrop. Nothing touches them afterward.
    // (OnDragEnded is fired by the session owner — the cross-window router — at the true end.)
    UI::InvokeHandlerGuarded(site,
                             [target, &hit, &payload, mods]
                             {
                                 DropRequest req{};
                                 req.payload = payload;
                                 req.hit = hit;
                                 req.mods = mods;
                                 const DropFeedback fb = target->CanDrop(req);
                                 if (fb.Allowed)
                                     target->PerformDrop(req);
                             });
}
} // namespace GameEngine::UI::Interaction
