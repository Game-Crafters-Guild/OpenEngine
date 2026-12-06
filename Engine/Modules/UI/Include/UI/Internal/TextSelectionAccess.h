#pragma once

#include "UI/ITextMeasurable.h"

namespace GameEngine
{

// The selected bytes a text element paints under its glyphs. Not part of the public text API:
// UI::TextRunSelection writes them and the generic text path reads them.
struct UITextSelectionAccess
{
    // How far, in logical px, the rows of the text reach past its border box: above it for the
    // first line's fill, below it for the last line's fill.
    struct RowReach
    {
        float AbovePx = 0.0f;
        float BelowPx = 0.0f;
    };

    static TextSegmentation::ByteRange SelectedBytes(const ITextMeasurable& text) { return text.m_SelectedBytes; }

    static bool SelectionFocused(const ITextMeasurable& text) { return text.m_SelectionFocused; }

    static bool SelectionFromLeftEdge(const ITextMeasurable& text) { return text.m_SelectionFromLeftEdge; }

    static std::optional<float> SelectionReachPx(const ITextMeasurable& text) { return text.m_SelectionReachPx; }

    static RowReach SelectionRowReach(const ITextMeasurable& text)
    {
        return {text.m_SelectionRowAbovePx, text.m_SelectionRowBelowPx};
    }

    // `fromLeftEdge`: the first line's fill starts at the border box's left edge. `reachPx`: how far
    // past the border box's right edge, in logical px, the last line's fill runs. `rows`: how far
    // above and below the border box the fills run. Returns whether anything changed.
    static bool SetSelection(ITextMeasurable& text, TextSegmentation::ByteRange bytes, bool focused,
                             bool fromLeftEdge, std::optional<float> reachPx, RowReach rows)
    {
        if (text.m_SelectedBytes.Begin == bytes.Begin && text.m_SelectedBytes.End == bytes.End &&
            text.m_SelectionFocused == focused && text.m_SelectionFromLeftEdge == fromLeftEdge &&
            text.m_SelectionReachPx == reachPx && text.m_SelectionRowAbovePx == rows.AbovePx &&
            text.m_SelectionRowBelowPx == rows.BelowPx)
            return false;
        text.m_SelectedBytes = bytes;
        text.m_SelectionFocused = focused;
        text.m_SelectionFromLeftEdge = fromLeftEdge;
        text.m_SelectionReachPx = reachPx;
        text.m_SelectionRowAbovePx = rows.AbovePx;
        text.m_SelectionRowBelowPx = rows.BelowPx;
        return true;
    }
};

} // namespace GameEngine
