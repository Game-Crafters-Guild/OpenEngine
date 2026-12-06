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
    if (m_Ghost && m_Ghost->GetParent() == nullptr)
    {
        m_Ghost = nullptr;
        m_GhostIcon = nullptr;
        m_GhostLabel = nullptr;
        m_GhostBadge = nullptr;
        m_LastGhostText.clear();
        m_LastGhostIconKind = DragGhostIconKind::None;
        m_LastGhostThumbnailEngineName.clear();
        m_LastGhostVisible = false;
        m_LastGhostX = 0;
        m_LastGhostY = 0;
    }
    if (m_Tooltip && m_Tooltip->GetParent() == nullptr)
    {
        m_Tooltip = nullptr;
        m_TooltipLabel = nullptr;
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

    if (!m_Ghost)
    {
        if (UIElement* el = root->FindById("ui-dnd-ghost"_sid))
        {
            m_Ghost = el;
            m_GhostIcon = m_Ghost->FindById("ui-dnd-ghost-icon"_sid);
            m_GhostLabel = dynamic_cast<Label*>(m_Ghost->FindById("ui-dnd-ghost-text"_sid));
            m_GhostBadge = dynamic_cast<Label*>(m_Ghost->FindById("ui-dnd-ghost-badge"_sid));
        }
    }

    // If a legacy/partial ghost exists in the tree, upgrade it in-place.
    if (m_Ghost)
    {
        if (!m_GhostIcon)
        {
            auto icon = std::make_unique<UIElement>();
            icon->SetId("ui-dnd-ghost-icon");
            icon->AddClass("dnd-ghost-icon");
            m_GhostIcon = icon.get();
            m_Ghost->AddChild(std::move(icon));
        }
        if (!m_GhostLabel)
        {
            auto lbl = std::make_unique<Label>();
            lbl->SetId("ui-dnd-ghost-text");
            lbl->AddClass("dnd-ghost-text");
            m_GhostLabel = lbl.get();
            m_Ghost->AddChild(std::move(lbl));
        }
        if (!m_GhostBadge)
        {
            auto badge = std::make_unique<Label>();
            badge->SetId("ui-dnd-ghost-badge");
            badge->AddClass("dnd-ghost-badge");
            badge->AddClass("hidden");
            m_GhostBadge = badge.get();
            m_Ghost->AddChild(std::move(badge));
        }
    }

    if (!m_Ghost)
    {
        auto ghost = std::make_unique<UIElement>();
        ghost->SetId("ui-dnd-ghost");
        ghost->AddClass("drag-ghost");
        ghost->AddClass("dnd-ghost");

        auto icon = std::make_unique<UIElement>();
        icon->SetId("ui-dnd-ghost-icon");
        icon->AddClass("dnd-ghost-icon");
        m_GhostIcon = icon.get();
        ghost->AddChild(std::move(icon));

        auto lbl = std::make_unique<Label>();
        lbl->SetId("ui-dnd-ghost-text");
        lbl->AddClass("dnd-ghost-text");
        m_GhostLabel = lbl.get();
        ghost->AddChild(std::move(lbl));

        auto badge = std::make_unique<Label>();
        badge->SetId("ui-dnd-ghost-badge");
        badge->AddClass("dnd-ghost-badge");
        badge->AddClass("hidden");
        m_GhostBadge = badge.get();
        ghost->AddChild(std::move(badge));

        m_Ghost = ghost.get();
        root->AddChild(std::move(ghost));
    }
    if (m_Ghost)
    {
        m_Ghost->Style()
            .Set(Style::Position, PositionType::Absolute)
            .Set(Style::PointerEvents, false)
            .Set(Style::ZIndex, 9400);
        if (!m_LastGhostVisible)
            m_Ghost->Style().Set(Style::Display, DisplayMode::None);
    }
}

void DragDropOverlay::EnsureTooltip(UIElement* root)
{
    if (!root)
        return;

    if (!m_Tooltip)
    {
        if (UIElement* el = root->FindById("ui-dnd-tooltip"_sid))
        {
            m_Tooltip = el;
            m_TooltipLabel = dynamic_cast<Label*>(m_Tooltip->FindById("ui-dnd-tooltip-text"_sid));
        }
    }

    // Upgrade legacy/partial tooltip.
    if (m_Tooltip && !m_TooltipLabel)
    {
        auto text = std::make_unique<Label>();
        text->SetId("ui-dnd-tooltip-text");
        text->AddClass("dnd-tooltip-text");
        m_TooltipLabel = text.get();
        m_Tooltip->AddChild(std::move(text));
    }

    if (!m_Tooltip)
    {
        auto tip = std::make_unique<UIElement>();
        tip->SetId("ui-dnd-tooltip");
        tip->AddClass("dnd-tooltip");

        auto text = std::make_unique<Label>();
        text->SetId("ui-dnd-tooltip-text");
        text->AddClass("dnd-tooltip-text");
        m_TooltipLabel = text.get();
        tip->AddChild(std::move(text));

        m_Tooltip = tip.get();
        root->AddChild(std::move(tip));
    }
    if (m_Tooltip)
    {
        m_Tooltip->Style()
            .Set(Style::Position, PositionType::Absolute)
            .Set(Style::PointerEvents, false)
            .Set(Style::ZIndex, 9500);
        if (!m_LastTooltipVisible)
            m_Tooltip->Style().Set(Style::Display, DisplayMode::None);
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
    const float reasonHeight = showReason && m_Tooltip ? m_Tooltip->GetLayoutHeight() : 0.0f;
    const float ghostHeight = m_Ghost ? m_Ghost->GetLayoutHeight() : 0.0f;

    // Ghost
    {
        const DragPayload& p = dnd.GetPayload();
        const bool showGhost = !p.DisplayLabel.empty() && !feedback.SuppressGhost;

        if (showGhost)
        {
            EnsureGhost(root);
            if (m_GhostLabel && m_LastGhostText != p.DisplayLabel)
            {
                m_LastGhostText = p.DisplayLabel;
                m_GhostLabel->SetText(m_LastGhostText);
            }
            if (m_GhostIcon)
            {
                const bool plateChanges = m_LastGhostIconKind != p.GhostIconKind ||
                                          m_LastGhostThumbnailEngineName != p.GhostThumbnailEngineName;
                if (m_LastGhostIconKind != p.GhostIconKind)
                {
                    const char* prev = GhostIconClassFor(m_LastGhostIconKind);
                    if (prev && *prev)
                        m_GhostIcon->RemoveClass(prev);
                    if (m_Ghost && m_LastGhostIconKind == DragGhostIconKind::Entity)
                        m_Ghost->RemoveClass("dnd-ghost-entity-row");
                    m_LastGhostIconKind = p.GhostIconKind;
                    const char* now = GhostIconClassFor(m_LastGhostIconKind);
                    if (now && *now)
                        m_GhostIcon->AddClass(now);
                    if (m_Ghost && m_LastGhostIconKind == DragGhostIconKind::Entity)
                        m_Ghost->AddClass("dnd-ghost-entity-row");
                }
                if (m_LastGhostThumbnailEngineName != p.GhostThumbnailEngineName)
                {
                    m_LastGhostThumbnailEngineName = p.GhostThumbnailEngineName;
                    if (!p.GhostThumbnailEngineName.empty())
                    {
                        m_GhostIcon->AddClass("dnd-ghost-icon-thumbnail");
                        constexpr std::string_view kEnginePrefix = "engine:";
                        constexpr std::string_view kFilePrefix = "file:";
                        constexpr std::string_view kEditorPrefix = "editor:";
                        const std::string& thumbnail = p.GhostThumbnailEngineName;
                        if (thumbnail.size() > kEnginePrefix.size() && thumbnail.starts_with(kEnginePrefix))
                        {
                            m_GhostIcon->Style()
                                .Set(Style::BackgroundImage,
                                     BackgroundImageSource::Resource(thumbnail.substr(kEnginePrefix.size())))
                                .Set(Style::BackgroundSize, BackgroundSizeValue{BackgroundSizeMode::Contain});
                        }
                        else if (thumbnail.size() > kFilePrefix.size() && thumbnail.starts_with(kFilePrefix))
                        {
                            UI::Layout::SetBackgroundPath(*m_GhostIcon, thumbnail.substr(kFilePrefix.size()));
                        }
                        else if (thumbnail.size() > kEditorPrefix.size() && thumbnail.starts_with(kEditorPrefix))
                        {
                            // SetBackgroundPath with the editor mount's alias, which it does not take.
                            BackgroundImageSource source{};
                            source.Kind = BackgroundImageSource::SourceKind::Path;
                            source.Value = thumbnail.substr(kEditorPrefix.size());
                            source.SourceAlias = "editor";
                            m_GhostIcon->Style()
                                .Set(Style::BackgroundImage, source)
                                .Set(Style::BackgroundRepeatProp, BackgroundRepeat::NoRepeat)
                                .Set(Style::BackgroundSize, BackgroundSizeValue{BackgroundSizeMode::Contain})
                                .Set(Style::BackgroundPosition, BackgroundPositionValue::Percent(50.0f, 50.0f))
                                .Reset(Style::BackgroundTint);
                            m_GhostIcon->MarkDirty(UIElement::VisualDirty);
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
                            m_GhostIcon->Style()
                                .Set(Style::BackgroundImage, BackgroundImageSource::Resource(std::move(path)))
                                .Set(Style::BackgroundSize, BackgroundSizeValue{BackgroundSizeMode::Contain})
                                .Set(Style::BackgroundPosition, BackgroundPositionValue::Percent(0.5f, 0.5f))
                                .Set(Style::BackgroundRepeatProp, BackgroundRepeat::NoRepeat);
                        }
                    }
                    else
                    {
                        m_GhostIcon->RemoveClass("dnd-ghost-icon-thumbnail");
                        m_GhostIcon->Style().Reset(Style::BackgroundImage).Reset(Style::BackgroundSize);
                    }
                }
                // A thumbnail ghost floats its picture with no plate; an entity row keeps its row plate.
                if (m_Ghost && plateChanges)
                {
                    if (!m_LastGhostThumbnailEngineName.empty() && m_LastGhostIconKind != DragGhostIconKind::Entity)
                        m_Ghost->AddClass("dnd-ghost-has-thumbnail");
                    else
                        m_Ghost->RemoveClass("dnd-ghost-has-thumbnail");
                }
            }

            // Optional app-provided renderer hook (per payload type).
            if (m_Ghost && m_GhostIcon && m_GhostLabel)
            {
                if (const DragGhostRendererEntry* r = FindDragGhostRenderer(p.TypeId))
                {
                    if (r->fn)
                        r->fn(p, dnd.GetCurrentMods(), *m_Ghost, *m_GhostIcon, *m_GhostLabel, m_GhostBadge, r->userData);
                }
            }

            if (m_Ghost)
            {
                // The ghost heads a stack under the pointer; a refusal reason sits under the ghost.
                const float width = std::max(m_Ghost->GetLayoutWidth(), kUnmeasuredSizePx);
                const float stackHeight = ghostHeight + (reasonHeight > 0.0f ? kOverlayGapPx + reasonHeight : 0.0f);
                const float x = ClampToViewport(mouseX + kRightOfPointerPx, width, viewportW);
                const float y = StackTopNearPointer(hit, mouseY, stackHeight, viewportH);
                const int xi = (int)std::lround(x);
                const int yi = (int)std::lround(y);
                if (!m_LastGhostVisible || xi != m_LastGhostX || yi != m_LastGhostY)
                {
                    m_Ghost->Style()
                        .Set(Style::Display, DisplayMode::Flex)
                        .Set(Style::PositionLeft, StyleLength::Px((float)xi))
                        .Set(Style::PositionTop, StyleLength::Px((float)yi));
                    m_LastGhostX = xi;
                    m_LastGhostY = yi;
                }
                m_LastGhostVisible = true;
            }
        }
        else if (m_Ghost)
        {
            if (m_LastGhostVisible)
            {
                m_Ghost->Style().Set(Style::Display, DisplayMode::None);
                m_LastGhostVisible = false;
            }
        }
    }

    // Tooltip (shows DropFeedback.reason near the cursor when invalid).
    {
        if (showReason)
        {
            EnsureTooltip(root);
            if (m_TooltipLabel && m_LastTooltipText != feedback.Reason)
            {
                m_LastTooltipText = feedback.Reason;
                m_TooltipLabel->SetText(m_LastTooltipText);
            }
            if (m_Tooltip)
            {
                const float width = std::max(m_Tooltip->GetLayoutWidth(), kUnmeasuredSizePx);
                const float x = ClampToViewport(mouseX + kRightOfPointerPx, width, viewportW);
                const float y = m_LastGhostVisible ? static_cast<float>(m_LastGhostY) + ghostHeight + kOverlayGapPx
                                                   : StackTopNearPointer(hit, mouseY, reasonHeight, viewportH);
                const int xi = (int)std::lround(x);
                const int yi = (int)std::lround(y);
                if (!m_LastTooltipVisible || xi != m_LastTooltipX || yi != m_LastTooltipY)
                {
                    m_Tooltip->Style()
                        .Set(Style::Display, DisplayMode::Flex)
                        .Set(Style::PositionLeft, StyleLength::Px((float)xi))
                        .Set(Style::PositionTop, StyleLength::Px((float)yi));
                    m_LastTooltipX = xi;
                    m_LastTooltipY = yi;
                }
                m_LastTooltipVisible = true;
            }
        }
        else if (m_Tooltip)
        {
            if (m_LastTooltipVisible)
            {
                m_Tooltip->Style().Set(Style::Display, DisplayMode::None);
                m_LastTooltipVisible = false;
            }
        }
    }
}

void DragDropOverlay::Hide()
{
    ResetIfDetached();
    if (m_Ghost)
    {
        m_Ghost->Style().Set(Style::Display, DisplayMode::None);
    }
    if (m_Tooltip)
    {
        m_Tooltip->Style().Set(Style::Display, DisplayMode::None);
    }
    m_LastGhostVisible = false;
    m_LastTooltipVisible = false;
}
} // namespace GameEngine::UI::Interaction
