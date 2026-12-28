#include "UI/UIManager.h"
#include "UIManager_Internal.h"

#include "UI/ResolvedStyle.h"
#include "UI/UIElement.h"

#include "Types/FunctionRef.h"

namespace GameEngine
{

namespace
{

template <typename T>
void InheritField(bool declared, T& field, const T& parentValue, bool& changed)
{
    if (declared || field == parentValue)
        return;
    field = parentValue;
    changed = true;
}

// Copies each inherited property that the child does not declare. Font size is resolved later by
// ResolveFontSize, because a declared percentage needs the parent's value. Returns true when a field changed.
bool InheritProperties(VisualStyle& child, const VisualStyle& parent)
{
    bool changed = false;
    InheritField(child.HasColor, child.Color, parent.Color, changed);
    InheritField(child.HasFontWeight, child.FontWeight, parent.FontWeight, changed);
    InheritField(child.HasFontStyle, child.FontStyle, parent.FontStyle, changed);
    InheritField(child.HasFontVariant, child.FontVariant, parent.FontVariant, changed);
    InheritField(child.HasFontFamily, child.FontFamily, parent.FontFamily, changed);
    InheritField(child.HasTextAlign, child.TextAlign, parent.TextAlign, changed);
    InheritField(child.HasTextAlign, child.TextAlignSpecified, parent.TextAlignSpecified, changed);
    InheritField(child.HasWordBreak, child.WordBreak, parent.WordBreak, changed);
    InheritField(child.HasOverflowWrap, child.OverflowWrap, parent.OverflowWrap, changed);
    InheritField(child.HasWhiteSpace, child.WhiteSpace, parent.WhiteSpace, changed);
    InheritField(child.HasLineHeight, child.LineHeight, parent.LineHeight, changed);
    InheritField(child.HasLetterSpacing, child.LetterSpacing, parent.LetterSpacing, changed);
    InheritField(child.HasCursor, child.Cursor, parent.Cursor, changed);
    InheritField(child.HasVisibility, child.Visible, parent.Visible, changed);
    InheritField(child.HasPointerEvents, child.PointerEvents, parent.PointerEvents, changed);
    return changed;
}

bool NeedsStyleResolve(const UIElement* el)
{
    return el && el->IsDirty(UIElement::StyleResolveDirty | UIElement::SubtreeStyleResolveDirty);
}

// Visits a child only when it is marked or when this element's inherited output changed.
// onPendingStyleApplied receives each element whose late override applies before its cascade.
void ResolveRecursive(UIElement* el, const VisualStyle* parentVisual, uint32_t& visits,
                      FunctionRef<void(const UIElement&)> onPendingStyleApplied)
{
    if (!el)
        return;

    ++visits;
    // A written style can differ from the last one in any field, so every child must see it.
    bool visitAllChildren = el->IsDirty(UIElement::StyleResolveDirty);
    el->ClearDirty(UIElement::StyleResolveDirty | UIElement::SubtreeStyleResolveDirty);

    ResolvedStyle& rs = el->GetMutableResolvedStyle();

    if (parentVisual && InheritProperties(rs.Visual, *parentVisual))
        visitAllChildren = true;

    // Applies the overrides that code set after the frame's cascade: a handler, a
    // posted action, or a write between Update and the render.
    if (el->Style().IsVisualDirty() || el->Style().IsLayoutDirty())
    {
        ApplyOverridesToResolvedStyle(rs, el->Style());
        visitAllChildren = true;
        // The element waits for its cascade (a subtree property raises that mark):
        // its children read the new value only in a full regen.
        if (el->IsDirty(UIElement::StyleDirty))
            onPendingStyleApplied(*el);
    }

    // Both the inherit case and the percentage case, against the parent's
    // computed size — the root has no parent and uses the initial value. Runs
    // after the overrides because one of them may have just declared a
    // percentage, and it is idempotent, so re-running it on an already-resolved
    // style is a no-op rather than a compounding scale.
    const float fontSizeBefore = rs.Visual.FontSize;
    ResolveFontSize(rs.Visual, parentVisual ? parentVisual->FontSize : kInitialFontSizePx);
    if (rs.Visual.FontSize != fontSizeBefore)
        visitAllChildren = true;

    rs.Visual.Opacity = rs.Visual.LocalOpacity;
    el->Style().ClearDirty();

    const VisualStyle* thisVisual = &rs.Visual;

    for (auto& child : el->GetChildren())
    {
        if (visitAllChildren || NeedsStyleResolve(child.get()))
            ResolveRecursive(child.get(), thisVisual, visits, onPendingStyleApplied);
    }

    UIElement* tgt = el->GetMountTarget();
    if (visitAllChildren || NeedsStyleResolve(tgt))
        ResolveRecursive(tgt, thisVisual, visits, onPendingStyleApplied);
}

} // namespace

void UIManager::ResolveStyles()
{
    if (!m_Root)
        return;
    // Runs only when a resolved style can have changed. exchange(false) first, so a mark raised during
    // the walk re-arms the flag; acquire pairs with the marking side's release store.
    if (!m_ResolvedStylesDirty.exchange(false, std::memory_order_acquire))
        return;
    // The walk enters only the subtrees that carry a style resolve mark.
    m_LastStyleResolveVisits = 0;
    if (NeedsStyleResolve(m_Root.get()))
        ResolveRecursive(m_Root.get(), nullptr, m_LastStyleResolveVisits,
                         [this](const UIElement& element) { RequestRegenForRestyle(element); });
}

const ResolvedStyle* UIManager::TryGetResolvedStyleFor(const UIElement* el) const
{
    if (!el)
        return nullptr;
    return &el->GetResolvedStyle();
}

} // namespace GameEngine

// ApplyOverridesToResolvedStyle -> StyleApplier.cpp
// RefreshDynamicStyleAnalysis -> UIManager_StyleAnalysis.cpp
