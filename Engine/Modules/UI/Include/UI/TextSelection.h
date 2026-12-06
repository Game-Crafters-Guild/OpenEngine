#pragma once

#include "UI/ResolvedStyle.h"
#include "UI/UIPrimitive.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace GameEngine::UI {

/// The fill every text control paints behind selected text, packed RGBA8: the element's
/// `selection-color` only (never its border), its alpha scaled by 0x66/0xFF while the control
/// holds the focus and by 0x44/0xFF when it does not.
[[nodiscard]] inline uint32_t PackedTextSelectionFill(const VisualStyle& style, bool focused)
{
    constexpr uint32_t kFocusedAlpha = 0x66u;
    constexpr uint32_t kUnfocusedAlpha = 0x44u;
    const uint32_t stateAlpha = focused ? kFocusedAlpha : kUnfocusedAlpha;
    const uint32_t alpha = ((style.SelectionColor >> 24) * stateAlpha + 127u) / 255u;
    return PackFromARGB((alpha << 24) | (style.SelectionColor & 0x00FFFFFFu));
}

/// The index into a line's caret map (FontAtlas::BuildCaretMapUtf8, in the unit of `x`) nearest
/// to `x`. Of equal distances the first wins, so a caret never lands inside a multi-byte
/// character, whose bytes share one x. 0 for an empty map.
[[nodiscard]] inline size_t NearestCaretByte(std::span<const float> caretX, float x)
{
    size_t best = 0;
    for (size_t index = 1; index < caretX.size(); ++index)
    {
        if (std::fabs(x - caretX[index]) < std::fabs(x - caretX[best]))
            best = index;
    }
    return best;
}

/// The part of one laid-out line that a selection covers, from the line's left edge, in the unit
/// of the line's caret map.
struct TextSelectionSpan
{
    float Left = 0.0f;
    float Width = 0.0f;
};

/// What [`selStart`, `selEnd`) covers of the line of bytes [`lineStart`, `lineEnd`), whose caret
/// map `caretX` starts at `lineStart`. A selection that runs past the line's end and covers none
/// of its glyphs gets `emptyLineWidth`, so the line break reads as selected.
[[nodiscard]] inline std::optional<TextSelectionSpan> SelectedSpanOnLine(std::span<const float> caretX,
                                                                        size_t lineStart, size_t lineEnd,
                                                                        size_t selStart, size_t selEnd,
                                                                        float emptyLineWidth)
{
    if (selStart >= selEnd || selStart > lineEnd || selEnd < lineStart)
        return std::nullopt;
    // A byte past the map's end takes its last position: the caret after the line's last glyph.
    const size_t lastCaret = caretX.empty() ? 0 : caretX.size() - 1;
    const size_t first = std::min((selStart > lineStart ? selStart : lineStart) - lineStart, lastCaret);
    const size_t last = std::min((selEnd < lineEnd ? selEnd : lineEnd) - lineStart, lastCaret);
    const float left = caretX.empty() ? 0.0f : caretX[first];
    const float right = caretX.empty() ? 0.0f : caretX[last];
    if (right > left)
        return TextSelectionSpan{left, right - left};
    if (selEnd > lineEnd)
        return TextSelectionSpan{left, emptyLineWidth};
    return std::nullopt;
}

} // namespace GameEngine::UI
