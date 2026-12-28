#include "UI/Interaction/DragDrop/DragDropOverlay.h"

#include "UI/Controls/Label.h"
#include "UI/Interaction/DragDrop/DragDropManager.h"
#include "UI/Interaction/DragDrop/DragDropGhostRendererRegistry.h"
#include "UI/Interaction/Payload.h"
#include "UI/Layout/ElementOverrideHelpers.h"
#include "UI/UIElement.h"
#include "UI/StyleProperties.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <string_view>

namespace GameEngine::UI::Interaction
{
static const char* GhostIconClassFor(DragGhostIconKind k)
{
    switch (k)
    {
        case DragGhostIconKind::AssetFile: return "dnd-ghost-icon-asset-file";
        case DragGhostIconKind::AssetFolder: return "dnd-ghost-icon-asset-folder";
        case DragGhostIconKind::Entity: return "dnd-ghost-icon-entity";
        case DragGhostIconKind::None:
        default: return "";
    }
}

static float ClampToViewport(float x, float w, float viewportW)
{
    if (viewportW <= 0.0f || w <= 0.0f)
        return x;
    if (x < 0.0f)
        return 0.0f;
    const float maxX = viewportW - w;
    if (x > maxX)
        return std::max(0.0f, maxX);
    return x;
}

// What the overlay shows sits right of the pointer's arrow and below its tip, so it covers neither
// the pointer nor the item under it. Logical pixels.
constexpr float kRightOfPointerPx = 16.0f;
constexpr float kBelowPointerPx = 24.0f;
constexpr float kOverlayGapPx = 4.0f;
// The size an element of the overlay takes before its first layout, in logical pixels.
constexpr float kUnmeasuredSizePx = 1.0f;

// The top of a stack of `height` under the pointer and clear of the hovered item; above them when
// the stack does not fit under them in the window.
static float StackTopNearPointer(const DropHit& hit, float mouseY, float height, float viewportH)
{
    float top = mouseY + kBelowPointerPx;
    if (hit.HasItemSpan)
        top = std::max(top, hit.ItemBottom + kOverlayGapPx);
    if (viewportH > 0.0f && top + height > viewportH)
    {
        float bottom = mouseY - kOverlayGapPx;
        if (hit.HasItemSpan)
            bottom = std::min(bottom, hit.ItemTop - kOverlayGapPx);
        top = bottom - height;
    }
    return ClampToViewport(top, std::max(height, kUnmeasuredSizePx), viewportH);
}

void DragDropOverlay::ResetIfDetached()
{
    if (const UIElement* ghost = m_Ghost.Get(); !ghost || !ghost->GetParent())
    {
        m_Ghost = {};
        m_GhostIcon = {};
        m_GhostLabel = {};
        m_GhostBadge = {};
        m_LastGhostText.clear();
        m_LastGhostIconKind = DragGhostIconKind::None;
        m_LastGhostThumbnailEngineName.clear();
        m_LastGhostVisible = false;
        m_LastGhostX = 0;
        m_LastGhostY = 0;
    }
    if (const UIElement* tooltip = m_Tooltip.Get(); !tooltip || !tooltip->GetParent())
    {
        m_Tooltip = {};
        m_TooltipLabel = {};
        m_LastTooltipText.clear();
        m_LastTooltipVisible = false;
        m_LastTooltipX = 0;
        m_LastTooltipY = 0;
    }
}

void DragDropOverlay::EnsureGhost(UIElement* root)
{
    if (!root)
        return;

    UIElement* ghost = m_Ghost.Get();
    if (!ghost)
    {
        ghost = root->FindById("ui-dnd-ghost"_sid);
        if (ghost)
        {
            m_Ghost = UIElement::MakeWeakRef(ghost);
            m_GhostIcon = UIElement::MakeWeakRef(ghost->FindById("ui-dnd-ghost-icon"_sid));
            m_GhostLabel = UIElement::MakeWeakRef(dynamic_cast<Label*>(ghost->FindById("ui-dnd-ghost-text"_sid)));
            m_GhostBadge = UIElement::MakeWeakRef(dynamic_cast<Label*>(ghost->FindById("ui-dnd-ghost-badge"_sid)));
        }
    }

    // If a legacy/partial ghost exists in the tree, upgrade it in-place.
    if (ghost)
    {
        if (!m_GhostIcon.Get())
        {
            auto icon = std::make_unique<UIElement>();
            icon->SetId("ui-dnd-ghost-icon");
            icon->AddClass("dnd-ghost-icon");
            m_GhostIcon = UIElement::MakeWeakRef(icon.get());
            ghost->AddChild(std::move(icon));
        }
        if (!m_GhostLabel.Get())
        {
            auto lbl = std::make_unique<Label>();
            lbl->SetId("ui-dnd-ghost-text");
            lbl->AddClass("dnd-ghost-text");
            m_GhostLabel = UIElement::MakeWeakRef(lbl.get());
            ghost->AddChild(std::move(lbl));
        }
        if (!m_GhostBadge.Get())
        {
            auto badge = std::make_unique<Label>();
            badge->SetId("ui-dnd-ghost-badge");
            badge->AddClass("dnd-ghost-badge");
            badge->AddClass("hidden");
            m_GhostBadge = UIElement::MakeWeakRef(badge.get());
            ghost->AddChild(std::move(badge));
        }
    }

    if (!ghost)
    {
        auto created = std::make_unique<UIElement>();
        created->SetId("ui-dnd-ghost");
        created->AddClass("drag-ghost");
        created->AddClass("dnd-ghost");

        auto icon = std::make_unique<UIElement>();
        icon->SetId("ui-dnd-ghost-icon");
        icon->AddClass("dnd-ghost-icon");
        m_GhostIcon = UIElement::MakeWeakRef(icon.get());
        created->AddChild(std::move(icon));

        auto lbl = std::make_unique<Label>();
        lbl->SetId("ui-dnd-ghost-text");
        lbl->AddClass("dnd-ghost-text");
        m_GhostLabel = UIElement::MakeWeakRef(lbl.get());
        created->AddChild(std::move(lbl));

        auto badge = std::make_unique<Label>();
        badge->SetId("ui-dnd-ghost-badge");
        badge->AddClass("dnd-ghost-badge");
        badge->AddClass("hidden");
        m_GhostBadge = UIElement::MakeWeakRef(badge.get());
        created->AddChild(std::move(badge));

        ghost = created.get();
        m_Ghost = UIElement::MakeWeakRef(ghost);
        root->AddChild(std::move(created));
    }
    if (ghost)
    {
        ghost->Style()
            .Set(Style::Position, PositionType::Absolute)
            .Set(Style::PointerEvents, false)
            .Set(Style::ZIndex, 9400);
        if (!m_LastGhostVisible)
            ghost->Style().Set(Style::Display, DisplayMode::None);
    }
}

void DragDropOverlay::EnsureTooltip(UIElement* root)
{
    if (!root)
        return;

    UIElement* tooltip = m_Tooltip.Get();
    if (!tooltip)
    {
        tooltip = root->FindById("ui-dnd-tooltip"_sid);
        if (tooltip)
        {
            m_Tooltip = UIElement::MakeWeakRef(tooltip);
            m_TooltipLabel =
                UIElement::MakeWeakRef(dynamic_cast<Label*>(tooltip->FindById("ui-dnd-tooltip-text"_sid)));
        }
    }

    // Upgrade legacy/partial tooltip.
    if (tooltip && !m_TooltipLabel.Get())
    {
        auto text = std::make_unique<Label>();
        text->SetId("ui-dnd-tooltip-text");
        text->AddClass("dnd-tooltip-text");
        m_TooltipLabel = UIElement::MakeWeakRef(text.get());
        tooltip->AddChild(std::move(text));
    }

    if (!tooltip)
    {
        auto tip = std::make_unique<UIElement>();
        tip->SetId("ui-dnd-tooltip");
        tip->AddClass("dnd-tooltip");

        auto text = std::make_unique<Label>();
        text->SetId("ui-dnd-tooltip-text");
        text->AddClass("dnd-tooltip-text");
        m_TooltipLabel = UIElement::MakeWeakRef(text.get());
        tip->AddChild(std::move(text));

        tooltip = tip.get();
        m_Tooltip = UIElement::MakeWeakRef(tooltip);
        root->AddChild(std::move(tip));
    }
    if (tooltip)
    {
        tooltip->Style()
            .Set(Style::Position, PositionType::Absolute)
            .Set(Style::PointerEvents, false)
            .Set(Style::ZIndex, 9500);
        if (!m_LastTooltipVisible)
            tooltip->Style().Set(Style::Display, DisplayMode::None);
    }
}

void DragDropOverlay::Update(UIElement* root, const DragDropManager& dnd, float mouseX, float mouseY)
{
    ResetIfDetached();
    if (!root)
        return;

    const float viewportW = root->GetLayoutWidth();
    const float viewportH = root->GetLayoutHeight();
    const DropHit& hit = dnd.GetCurrentHit();
    const DropFeedback& feedback = dnd.GetCurrentFeedback();
    const bool showReason = !feedback.Allowed && !feedback.Reason.empty();
    const UIElement* shownTooltip = m_Tooltip.Get();
    const UIElement* shownGhost = m_Ghost.Get();
    const float reasonHeight = showReason && shownTooltip ? shownTooltip->GetLayoutHeight() : 0.0f;
    const float ghostHeight = shownGhost ? shownGhost->GetLayoutHeight() : 0.0f;

    // Ghost
    {
        const DragPayload& p = dnd.GetPayload();
        const bool showGhost = !p.DisplayLabel.empty() && !feedback.SuppressGhost;

        if (showGhost)
        {
            EnsureGhost(root);
            UIElement* ghost = m_Ghost.Get();
            UIElement* icon = m_GhostIcon.Get();
            Label* label = m_GhostLabel.Get();
            if (label && m_LastGhostText != p.DisplayLabel)
            {
                m_LastGhostText = p.DisplayLabel;
                label->SetText(m_LastGhostText);
            }
            if (icon)
            {
                const bool plateChanges = m_LastGhostIconKind != p.GhostIconKind ||
                                          m_LastGhostThumbnailEngineName != p.GhostThumbnailEngineName;
                if (m_LastGhostIconKind != p.GhostIconKind)
                {
                    const char* prev = GhostIconClassFor(m_LastGhostIconKind);
                    if (prev && *prev)
                        icon->RemoveClass(prev);
                    if (ghost && m_LastGhostIconKind == DragGhostIconKind::Entity)
                        ghost->RemoveClass("dnd-ghost-entity-row");
                    m_LastGhostIconKind = p.GhostIconKind;
                    const char* now = GhostIconClassFor(m_LastGhostIconKind);
                    if (now && *now)
                        icon->AddClass(now);
                    if (ghost && m_LastGhostIconKind == DragGhostIconKind::Entity)
                        ghost->AddClass("dnd-ghost-entity-row");
                }
                if (m_LastGhostThumbnailEngineName != p.GhostThumbnailEngineName)
                {
                    m_LastGhostThumbnailEngineName = p.GhostThumbnailEngineName;
                    if (!p.GhostThumbnailEngineName.empty())
                    {
                        icon->AddClass("dnd-ghost-icon-thumbnail");
                        constexpr std::string_view kEnginePrefix = "engine:";
                        constexpr std::string_view kFilePrefix = "file:";
                        constexpr std::string_view kEditorPrefix = "editor:";
                        const std::string& thumbnail = p.GhostThumbnailEngineName;
                        if (thumbnail.size() > kEnginePrefix.size() && thumbnail.starts_with(kEnginePrefix))
                        {
                            icon->Style()
                                .Set(Style::BackgroundImage,
                                     BackgroundImageSource::Resource(thumbnail.substr(kEnginePrefix.size())))
                                .Set(Style::BackgroundSize, BackgroundSizeValue{BackgroundSizeMode::Contain});
                        }
                        else if (thumbnail.size() > kFilePrefix.size() && thumbnail.starts_with(kFilePrefix))
                        {
                            UI::Layout::SetBackgroundPath(*icon, thumbnail.substr(kFilePrefix.size()));
                        }
                        else if (thumbnail.size() > kEditorPrefix.size() && thumbnail.starts_with(kEditorPrefix))
                        {
                            // SetBackgroundPath with the editor mount's alias, which it does not take.
                            BackgroundImageSource source{};
                            source.Kind = BackgroundImageSource::SourceKind::Path;
                            source.Value = thumbnail.substr(kEditorPrefix.size());
                            source.SourceAlias = "editor";
                            icon->Style()
                                .Set(Style::BackgroundImage, source)
                                .Set(Style::BackgroundRepeatProp, BackgroundRepeat::NoRepeat)
                                .Set(Style::BackgroundSize, BackgroundSizeValue{BackgroundSizeMode::Contain})
                                .Set(Style::BackgroundPosition, BackgroundPositionValue::Percent(50.0f, 50.0f))
                                .Reset(Style::BackgroundTint);
                            icon->MarkDirty(UIElement::VisualDirty);
                        }
                        else
                        {
                            std::string path = thumbnail;
                            for (char& c : path)
                                if (c == '\\')
                                    c = '/';
                            size_t n = 0;
                            while ((n = path.find('"', n)) != std::string::npos)
                            {
                                path.insert(n, "\\");
                                n += 2;
                            }
                            icon->Style()
                                .Set(Style::BackgroundImage, BackgroundImageSource::Resource(std::move(path)))
                                .Set(Style::BackgroundSize, BackgroundSizeValue{BackgroundSizeMode::Contain})
                                .Set(Style::BackgroundPosition, BackgroundPositionValue::Percent(0.5f, 0.5f))
                                .Set(Style::BackgroundRepeatProp, BackgroundRepeat::NoRepeat);
                        }
                    }
                    else
                    {
                        icon->RemoveClass("dnd-ghost-icon-thumbnail");
                        icon->Style().Reset(Style::BackgroundImage).Reset(Style::BackgroundSize);
                    }
                }
                // A thumbnail ghost floats its picture with no plate; an entity row keeps its row plate.
                if (ghost && plateChanges)
                {
                    if (!m_LastGhostThumbnailEngineName.empty() && m_LastGhostIconKind != DragGhostIconKind::Entity)
                        ghost->AddClass("dnd-ghost-has-thumbnail");
                    else
                        ghost->RemoveClass("dnd-ghost-has-thumbnail");
                }
            }

            // Optional app-provided renderer hook (per payload type).
            if (ghost && icon && label)
            {
                if (const DragGhostRendererEntry* r = FindDragGhostRenderer(p.TypeId))
                {
                    if (r->fn)
                        r->fn(p, dnd.GetCurrentMods(), *ghost, *icon, *label, m_GhostBadge.Get(), r->userData);
                }
            }

            if (ghost)
            {
                // The ghost heads a stack under the pointer; a refusal reason sits under the ghost.
                const float width = std::max(ghost->GetLayoutWidth(), kUnmeasuredSizePx);
                const float stackHeight = ghostHeight + (reasonHeight > 0.0f ? kOverlayGapPx + reasonHeight : 0.0f);
                const float x = ClampToViewport(mouseX + kRightOfPointerPx, width, viewportW);
                const float y = StackTopNearPointer(hit, mouseY, stackHeight, viewportH);
                const int xi = (int)std::lround(x);
                const int yi = (int)std::lround(y);
                if (!m_LastGhostVisible || xi != m_LastGhostX || yi != m_LastGhostY)
                {
                    ghost->Style()
                        .Set(Style::Display, DisplayMode::Flex)
                        .Set(Style::PositionLeft, StyleLength::Px((float)xi))
                        .Set(Style::PositionTop, StyleLength::Px((float)yi));
                    m_LastGhostX = xi;
                    m_LastGhostY = yi;
                }
                m_LastGhostVisible = true;
            }
        }
        else if (UIElement* ghost = m_Ghost.Get())
        {
            if (m_LastGhostVisible)
            {
                ghost->Style().Set(Style::Display, DisplayMode::None);
                m_LastGhostVisible = false;
            }
        }
    }

    // Tooltip (shows DropFeedback.reason near the cursor when invalid).
    {
        if (showReason)
        {
            EnsureTooltip(root);
            Label* label = m_TooltipLabel.Get();
            if (label && m_LastTooltipText != feedback.Reason)
            {
                m_LastTooltipText = feedback.Reason;
                label->SetText(m_LastTooltipText);
            }
            if (UIElement* tooltip = m_Tooltip.Get())
            {
                const float width = std::max(tooltip->GetLayoutWidth(), kUnmeasuredSizePx);
                const float x = ClampToViewport(mouseX + kRightOfPointerPx, width, viewportW);
                const float y = m_LastGhostVisible ? static_cast<float>(m_LastGhostY) + ghostHeight + kOverlayGapPx
                                                   : StackTopNearPointer(hit, mouseY, reasonHeight, viewportH);
                const int xi = (int)std::lround(x);
                const int yi = (int)std::lround(y);
                if (!m_LastTooltipVisible || xi != m_LastTooltipX || yi != m_LastTooltipY)
                {
                    tooltip->Style()
                        .Set(Style::Display, DisplayMode::Flex)
                        .Set(Style::PositionLeft, StyleLength::Px((float)xi))
                        .Set(Style::PositionTop, StyleLength::Px((float)yi));
                    m_LastTooltipX = xi;
                    m_LastTooltipY = yi;
                }
                m_LastTooltipVisible = true;
            }
        }
        else if (UIElement* tooltip = m_Tooltip.Get())
        {
            if (m_LastTooltipVisible)
            {
                tooltip->Style().Set(Style::Display, DisplayMode::None);
                m_LastTooltipVisible = false;
            }
        }
    }
}

void DragDropOverlay::Hide()
{
    ResetIfDetached();
    if (UIElement* ghost = m_Ghost.Get())
    {
        ghost->Style().Set(Style::Display, DisplayMode::None);
    }
    if (UIElement* tooltip = m_Tooltip.Get())
    {
        tooltip->Style().Set(Style::Display, DisplayMode::None);
    }
    m_LastGhostVisible = false;
    m_LastTooltipVisible = false;
}
} // namespace GameEngine::UI::Interaction
