#pragma once

#include "UI/TextSegmentation.h"

#include <memory>
#include <optional>
#include <string>

namespace GameEngine {

struct ResolvedStyle;

// Interface implemented by controls that participate in intrinsic text
// measurement and rendering (Label, TextInput, TextArea). Subclasses call
// UIElement::SetTextMeasurable in their constructor; UIManager queries it
// via GetTextMeasurable() instead of dynamic_cast.
// Also owns the per-element text shaping cache so non-text elements
// pay zero cost.
class ITextMeasurable
{
public:
    struct TextMeasureInfo
    {
        bool        HasText         = false;
        std::string Text;
        float       ExplicitFontSize = 0.0f;
    };

    ITextMeasurable();
    virtual ~ITextMeasurable();
    virtual void GetTextMeasureInfo(TextMeasureInfo& info,
                                    const ResolvedStyle& style) const = 0;
    virtual bool AllowWrapForMeasure() const { return false; }

    // Controls that render their own text (e.g. TextArea with per-line
    // caching) return true to skip the generic EmitTextPrimitives path.
    virtual bool HandlesOwnTextRendering() const { return false; }

    // Per-element text shaping cache (Pimpl). Lazy-allocated on first use.
    struct TextShapeCache;
    TextShapeCache& GetOrCreateTextShapeCache() const;

    // Discard cached glyph placements (e.g. when the owning UIManager changes
    // and the FontAtlas/texture registry is no longer valid).
    void ResetTextShapeCache() const;

    // Whether the most recent emission truncated this element's run via
    // text-overflow: ellipsis or ellipsis-middle. The tooltip overlay treats a truncated label
    // as its own tooltip, so hover reveals the full text.
    bool WasLastRunEllipsized() const;

    // The whole text that the shown text stands for, when the owner shows a short or cut form of it,
    // as a number field does; null otherwise. The tooltip overlay shows it on hover.
    virtual const std::string* GetWholeTextOfShortForm() const { return nullptr; }

private:
    friend struct UITextSelectionAccess;

    mutable std::unique_ptr<TextShapeCache> m_TextShapeCache;
    // The bytes of GetTextContent() a text selection covers, painted under the glyphs, and whether
    // its owner has the focus. Set only through UITextSelectionAccess.
    TextSegmentation::ByteRange m_SelectedBytes;
    bool m_SelectionFocused = false;
    // Whether the first line's fill starts at the border box's left edge: the text before it on the
    // row joins it, or the selection starts in an earlier text and the first line meets the left
    // edge of the content box.
    bool m_SelectionFromLeftEdge = false;
    // How far past the right edge of the border box, in logical px, the fill of the last line
    // runs: the gap to the next text on the same row; 0 when the selection goes on past this text
    // and the last line meets the right edge of the content box. Empty otherwise.
    std::optional<float> m_SelectionReachPx;
    // How far, in logical px, the row of the first line reaches above the border box (less than 0:
    // it starts inside it) and the row of the last line reaches below it. The fill covers each row.
    float m_SelectionRowAbovePx = 0.0f;
    float m_SelectionRowBelowPx = 0.0f;
};

} // namespace GameEngine
