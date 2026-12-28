#pragma once

#include <string>

#include "UI/Interaction/Payload.h"
#include "UI/UIElement.h"

namespace GameEngine
{
class Label;

namespace UI::Interaction
{
class DragDropManager;

// Owns the UI-only overlay widgets used during drag/drop (ghost + tooltip).
// This keeps UIManager_Update.cpp slim and avoids payload-specific branching there.
class DragDropOverlay final
{
  public:
    void Update(UIElement* root, const DragDropManager& dnd, float mouseX, float mouseY);
    void Hide();

  private:
    // Forgets the ghost, and the tooltip, that its tree destroyed or detached; the next one is made new.
    void ResetIfDetached();
    void EnsureGhost(UIElement* root);
    void EnsureTooltip(UIElement* root);

    // The ghost and the tooltip are children of the root, so a new root destroys them with the old tree.
    UIElement::WeakRef<> m_Ghost;
    UIElement::WeakRef<> m_GhostIcon;
    UIElement::WeakRef<Label> m_GhostLabel;
    UIElement::WeakRef<Label> m_GhostBadge;
    std::string m_LastGhostText;
    DragGhostIconKind m_LastGhostIconKind = DragGhostIconKind::None;
    std::string m_LastGhostThumbnailEngineName;
    bool m_LastGhostVisible = false;
    int m_LastGhostX = 0;
    int m_LastGhostY = 0;

    UIElement::WeakRef<> m_Tooltip;
    UIElement::WeakRef<Label> m_TooltipLabel;
    std::string m_LastTooltipText;
    bool m_LastTooltipVisible = false;
    int m_LastTooltipX = 0;
    int m_LastTooltipY = 0;
};

} // namespace UI::Interaction
} // namespace GameEngine

