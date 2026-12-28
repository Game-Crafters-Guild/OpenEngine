#pragma once

#include "UI/Interaction/DropTarget.h"
#include "UI/UIElement.h"

namespace GameEngine::UI
{
struct HandlerSite;
}

namespace GameEngine::UI::Interaction
{
// Per-window drag/drop state machine:
// - owns the active payload + session context
// - resolves hovered drop target from the current hovered element chain
// - drives drop preview + commit/cancel
//
// Every call into a drop target runs under the UI fault guard (UI::InvokeHandlerGuarded). A target
// that throws ends the session, which then calls no target again. A target that is destroyed during a
// session leaves it without a target until the next UpdateHover.
//
// Cross-window routing is done by an Editor-level router (outside UI module)
// which picks the active window/UIManager and feeds mouse+hover into this manager.
class DragDropManager final
{
  public:
    void BeginDrag(DragPayload payload, DragSessionContext ctx = {});
    void CancelDrag();
    bool IsDragging() const { return m_Dragging; }
    /// True while a session runs that the window's own pointer moves and ends. False with no session, and for
    /// a session that another program's drag drives (DragSessionContext::DrivenBySystemDrag).
    bool FollowsWindowPointer() const { return m_Dragging && !m_Ctx.DrivenBySystemDrag; }

    const DragPayload& GetPayload() const { return m_Payload; }
    void SetDisplayLabel(const std::string& label) { m_Payload.DisplayLabel = label; }
    const DragSessionContext& GetContext() const { return m_Ctx; }
    const DropHit& GetCurrentHit() const { return m_CurrentHit; }
    const DropFeedback& GetCurrentFeedback() const { return m_CurrentFeedback; }
    GameEngine::UIElement* GetCurrentTargetElement() const { return m_CurrentTargetEl.Get(); }
    int GetCurrentMods() const { return m_CurrentMods; }

    // Update hover target and previews. `hoveredLeaf` is the UIManager's current hovered element.
    void UpdateHover(GameEngine::UIElement* hoveredLeaf, float mouseX, float mouseY, int mods);
    void UpdateHover(GameEngine::UIElement* hoveredLeaf, float mouseX, float mouseY)
    {
        UpdateHover(hoveredLeaf, mouseX, mouseY, /*mods=*/0);
    }

    // Commit against the current hovered target (if allowed). Always ends the session.
    void CommitDrop(int mods);
    void CommitDrop() { CommitDrop(/*mods=*/0); }

    /// Asks the next UIManager update to commit the session against the target that the last UpdateHover
    /// resolved, with no modifiers. For a release that arrives outside the frame, inside another program's
    /// call. A cancel or a new session clears the request.
    void RequestCommit();
    bool IsCommitRequested() const { return m_Dragging && m_CommitRequested; }

    // Last pointer position passed to UpdateHover (absolute UI coordinates).
    float GetLastHoverMouseX() const { return m_LastHoverMouseX; }
    float GetLastHoverMouseY() const { return m_LastHoverMouseY; }

  private:
    // The drop target that the last UpdateHover resolved; null with none, and after its destruction.
    IDropTarget* CurrentTarget() const;
    void ClearPreview();
    // UpdateHover's work with targets. `site` names the target that each call goes to.
    void ResolveHover(GameEngine::UIElement* hoveredLeaf, float mouseX, float mouseY, int mods, UI::HandlerSite& site);
    // Steps the edge scroll of `target` when it scrolls during a drag, with the time since its previous step.
    void StepAutoScroll(GameEngine::UIElement* target, float mouseX, float mouseY, UI::HandlerSite& site);
    // Ends the session and forgets its target without a call to it.
    void ResetSession();

    bool m_Dragging = false;
    bool m_CommitRequested = false;
    DragPayload m_Payload{};
    DragSessionContext m_Ctx{};

    GameEngine::UIElement::WeakRef<> m_CurrentTargetEl;
    DropHit m_CurrentHit{};
    DropFeedback m_CurrentFeedback{};
    int m_CurrentMods = 0;

    float m_LastHoverMouseX = 0.0f;
    float m_LastHoverMouseY = 0.0f;

    // The target of the last edge-scroll step and the time of that step; null when the next step starts a hold.
    GameEngine::UIElement::WeakRef<> m_AutoScrollTargetEl;
    std::chrono::steady_clock::time_point m_LastAutoScrollStep{};
};
} // namespace GameEngine::UI::Interaction

