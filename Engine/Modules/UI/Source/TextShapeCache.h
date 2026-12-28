#pragma once

#include "UI/ITextMeasurable.h"
#include "UI/ResolvedStyle.h"
#include "Mathematics/Interpolation.h"
#include "Rendering/Text/FontAtlas.h"
#include "Rendering/Text/TextLayout.h"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <span>
#include <vector>

namespace GameEngine {

struct ITextMeasurable::TextShapeCache {
    // One visual line's glyph range and content width. text-align resolves per
    // line, so emission needs each line's own width rather than the block's.
    struct Line {
        float Width = 0.0f;
        size_t GlyphStart = 0;
        size_t GlyphEnd = 0;
        // Baseline in the block's Y-down frame — the space Glyphs[i].y is in.
        // Emission snaps each line against it so the baseline lands on a whole
        // device pixel; a per-glyph round would shred the run instead, because
        // Glyphs[i].y is that glyph's quad top, not the shared baseline.
        float BaselineY = 0.0f;
        // The bytes of the text the line shows, [ByteStart, ByteEnd).
        size_t ByteStart = 0;
        size_t ByteEnd = 0;
    };

    uint64_t Key = 0;
    size_t TextLength = 0;
    std::vector<Rendering::Text::FontAtlas::GlyphPlacement> Glyphs;
    std::vector<Line> Lines;
    float TotalWidth = 0.0f;
    // Font line height captured at shape time, so emission lays out against
    // exactly the metrics the shaping used and the parallel drain can build
    // glyph quads from a cache hit without reaching back into the atlas.
    float LineH = 0.0f;
    bool NeedsMultiline = false;
    // Resolved UAX #9 paragraph base direction of the shaped text.
    bool IsRightToLeft = false;
    // Any color (emoji) glyphs present. Worker-side quad building escalates
    // when set: color pages register lazily against an atlas-global content
    // generation, so a cross-item emoji pack during collect can route a full
    // GPU re-upload through a JobSystem worker via EmitGlyphRun.
    bool HasColorGlyphs = false;
    int ActualLineCount = 1;
    // "…" in this cache's font, size and color, for text-overflow: ellipsis or ellipsis-middle. Shaped
    // on the UI thread at cache build, so emission on any thread only reads it. Empty when the style
    // cuts no text; that flag is part of Key.
    std::vector<Rendering::Text::FontAtlas::GlyphPlacement> EllipsisGlyphs;
    float EllipsisWidth = 0.0f;
    // Whether the most recent emission actually truncated the run. Stamped by
    // EmitTextPrimitives — which may run on a JobSystem worker during the
    // drain, hence atomic — and read on the UI thread by the tooltip overlay
    // to offer a truncated label's full text on hover.
    std::atomic<bool> LastRunEllipsized{false};
    // Whether the most recent emission's visible glyphs passed the element's
    // clip box: wrapped or multi-line text taller than it, or a run wider than
    // it that no ellipsis ended inside it. Cut text keeps its own-text clip at
    // the padding box; text that fits lets the clip grow by the run's effect
    // reach. Stamped by EmitTextPrimitives (possibly on a drain worker) and read
    // by the next drain's collect phase on the UI thread, which rewrites the
    // clip slot before any worker emits and must reproduce the same shape.
    std::atomic<bool> LastRunCut{false};
};

// Where the generic text path draws a cached run in its content box, in device px. Emission places
// its glyphs and its selection fill with these, and UI::TextRunSelection hit-tests with them.

// What moves a run off its text-align: a TextInput aligns per run and scrolls, and a run that a
// TextInput scrolls or an ellipsis cuts starts at the content box's left edge.
struct DrawnRunAnchor
{
    bool IsInput = false;
    bool LeftAnchored = false;
};

// The height of one line box: the CSS line-height, or the font's own when it is normal.
inline float DrawnLineBoxPx(const ITextMeasurable::TextShapeCache& cache, const VisualStyle& style,
                            float contentScale)
{
    const float lineBox = Rendering::Text::TextLayout::ResolveLineBoxPx(style.LineHeight, style.FontSize, contentScale);
    return lineBox > 0.0f ? lineBox : cache.LineH;
}

// Effective horizontal alignment for a run: when CSS did not specify text-align
// on this element or an ancestor, RTL paragraphs align to the right start edge.
inline TextAlign EffectiveTextAlign(const VisualStyle& style, bool isRightToLeft)
{
    if (!style.TextAlignSpecified && isRightToLeft)
        return TextAlign::Right;
    return style.TextAlign;
}

// How far the whole run starts from the content box's left edge: text-align on `runWidth`, the
// width of its widest line. A text input's caret and selection overlay use it with the measured width.
inline float DrawnBlockLeftPx(float runWidth, TextAlign align, float contentWidth, const DrawnRunAnchor& anchor)
{
    if (anchor.LeftAnchored)
        return 0.0f;
    if (align == TextAlign::Center)
        return (contentWidth - runWidth) * 0.5f;
    if (align == TextAlign::Right)
        return contentWidth - runWidth;
    return 0.0f;
}

// Whether text-align resolves on each line's own width: a block of several lines in an element that is
// not a text input.
inline bool DrawnLinesAlignEach(const ITextMeasurable::TextShapeCache& cache, TextAlign align,
                                const DrawnRunAnchor& anchor)
{
    return align != TextAlign::Left && !anchor.IsInput && cache.Lines.size() > 1;
}

// How far line `index` starts from the content box's left edge, before an input's scroll.
inline float DrawnLineLeftPx(const ITextMeasurable::TextShapeCache& cache, size_t index, TextAlign align,
                             float contentWidth, const DrawnRunAnchor& anchor)
{
    if (!DrawnLinesAlignEach(cache, align, anchor))
        return DrawnBlockLeftPx(cache.TotalWidth, align, contentWidth, anchor);
    const float slack = contentWidth - cache.Lines[index].Width;
    return align == TextAlign::Center ? slack * 0.5f : slack;
}

// How far the block's first line box starts below the content box's top: one line is centered in
// the box, a block of several starts at its top.
inline float DrawnBlockTopPx(const ITextMeasurable::TextShapeCache& cache, float contentHeight, float lineBox)
{
    return cache.ActualLineCount <= 1 ? (contentHeight - lineBox) * 0.5f : 0.0f;
}

// How far the line box of line `index` starts below the content box's top.
inline float DrawnLineTopPx(const ITextMeasurable::TextShapeCache& cache, size_t index, float contentHeight,
                            float lineBox)
{
    return DrawnBlockTopPx(cache, contentHeight, lineBox) + cache.Lines[index].BaselineY - cache.Lines.front().BaselineY;
}

// Where text-overflow cuts a line in pen space (device px): [0, HeadEnd) stays put, "…" spans
// EllipsisWidth from EllipsisPenX, and [TailBegin, size) shifts from TailPenX by TailShiftX.
// When IsStartCut is true (RTL end-edge ellipsis), there is no head and hidden carets span [0, TailPenX).
struct EllipsisCut
{
    size_t HeadEnd = 0;
    size_t TailBegin = 0;
    float EllipsisPenX = 0.0f;
    float EllipsisWidth = 0.0f;
    float TailPenX = 0.0f;
    float TailShiftX = 0.0f;
    bool IsStartCut = false;
};

// The glyphs whose quads end at or before `limit`, and the "…" pen where the first dropped glyph
// began, clamped into [0, limit]. Glyph x is a pen-space quad edge in visual order, so it grows
// along the line; the line is always drawn left to right, whatever `direction` says.
inline EllipsisCut CutHeadForEllipsis(std::span<const Rendering::Text::FontAtlas::GlyphPlacement> glyphs,
                                      float limit, float lineWidth, float ellipsisWidth)
{
    EllipsisCut cut;
    while (cut.HeadEnd < glyphs.size() && glyphs[cut.HeadEnd].x + glyphs[cut.HeadEnd].width <= limit)
        ++cut.HeadEnd;
    const float dropped = cut.HeadEnd < glyphs.size() ? glyphs[cut.HeadEnd].x : limit;
    cut.EllipsisPenX = std::max(0.0f, std::min(dropped, limit));
    cut.EllipsisWidth = ellipsisWidth;
    cut.TailBegin = glyphs.size();
    cut.TailPenX = lineWidth;
    cut.TailShiftX = cut.EllipsisPenX + ellipsisWidth - lineWidth;
    return cut;
}

// `ellipsis` for LTR: the "…" sits at the line's right end edge inside `contentW`.
inline EllipsisCut CutEndForEllipsis(std::span<const Rendering::Text::FontAtlas::GlyphPlacement> glyphs,
                                     float lineWidth, float contentW, float ellipsisWidth)
{
    return CutHeadForEllipsis(glyphs, contentW - ellipsisWidth, lineWidth, ellipsisWidth);
}

// `ellipsis` for RTL: keeps the right-hand start of the run flush against `contentW`
// and places the "…" at the left end edge, all inside [0, contentW].
inline EllipsisCut CutEndForRtlEllipsis(std::span<const Rendering::Text::FontAtlas::GlyphPlacement> glyphs,
                                          float lineWidth, float contentW, float ellipsisWidth)
{
    const float room = contentW - ellipsisWidth;
    EllipsisCut cut;
    cut.HeadEnd = 0;
    cut.TailBegin = glyphs.size();
    cut.EllipsisWidth = ellipsisWidth;
    cut.TailPenX = lineWidth;
    cut.TailShiftX = contentW - lineWidth;
    cut.IsStartCut = true;
    while (cut.TailBegin > 0 && lineWidth - glyphs[cut.TailBegin - 1].x <= room)
        --cut.TailBegin;
    if (cut.TailBegin < glyphs.size())
    {
        float minTailX = glyphs[cut.TailBegin].x;
        for (size_t i = cut.TailBegin + 1; i < glyphs.size(); ++i)
            minTailX = std::min(minTailX, glyphs[i].x);
        cut.TailPenX = minTailX;
        cut.EllipsisPenX = std::max(0.0f, minTailX + cut.TailShiftX - ellipsisWidth);
    }
    else
    {
        cut.EllipsisPenX = std::max(0.0f, contentW - ellipsisWidth);
    }
    return cut;
}

// The most of the room that `ellipsis-middle` gives the head; the tail takes the rest.
inline constexpr float kMiddleCutHeadShare = 0.5f;

// `ellipsis-middle`: the head takes at most kMiddleCutHeadShare of the room that the "…" leaves in
// `contentW`, and the tail takes the rest from the end of the line (`lineWidth` wide), so the end of
// a path or a name keeps the larger share. The tail starts right after the "…".
inline EllipsisCut CutMiddleForEllipsis(std::span<const Rendering::Text::FontAtlas::GlyphPlacement> glyphs,
                                        float lineWidth, float contentW, float ellipsisWidth)
{
    const float room = contentW - ellipsisWidth;
    EllipsisCut cut = CutHeadForEllipsis(glyphs, room * kMiddleCutHeadShare, lineWidth, ellipsisWidth);
    const float tailRoom = room - cut.EllipsisPenX;
    while (cut.TailBegin > cut.HeadEnd && lineWidth - glyphs[cut.TailBegin - 1].x <= tailRoom)
        --cut.TailBegin;
    if (cut.TailBegin < glyphs.size())
    {
        cut.TailPenX = glyphs[cut.TailBegin].x;
        cut.TailShiftX = cut.EllipsisPenX + ellipsisWidth - cut.TailPenX;
    }
    return cut;
}

// The cut that `mode` (Ellipsis or EllipsisMiddle) makes in line `index` of a run wider than
// `contentWidth`, in device px. Emission draws with it, and the selection fill and the hit test map carets with it.
inline EllipsisCut CutLineForEllipsis(const ITextMeasurable::TextShapeCache& cache, size_t index,
                                      TextOverflowMode mode, float contentWidth)
{
    const ITextMeasurable::TextShapeCache::Line& line = cache.Lines[index];
    const size_t begin = std::min(line.GlyphStart, cache.Glyphs.size());
    const size_t end = std::min(line.GlyphEnd, cache.Glyphs.size());
    const std::span<const Rendering::Text::FontAtlas::GlyphPlacement> glyphs{cache.Glyphs.data() + begin, end - begin};
    if (mode == TextOverflowMode::EllipsisMiddle)
        return CutMiddleForEllipsis(glyphs, line.Width, contentWidth, cache.EllipsisWidth);
    if (cache.IsRightToLeft)
        return CutEndForRtlEllipsis(glyphs, line.Width, contentWidth, cache.EllipsisWidth);
    return CutEndForEllipsis(glyphs, line.Width, contentWidth, cache.EllipsisWidth);
}

// Moves the carets of a cut line (pen x per byte) to where they are drawn: a head caret stays, a tail
// caret moves with the tail, and the carets of the hidden glyphs spread over the "…" in order.
inline void MapCaretsThroughEllipsisCut(const EllipsisCut& cut, std::span<float> caretX)
{
    const float hiddenStart = cut.IsStartCut ? 0.0f : cut.EllipsisPenX;
    for (float& x : caretX)
    {
        if (!cut.IsStartCut && x <= cut.EllipsisPenX)
            continue;
        if (x >= cut.TailPenX)
            x += cut.TailShiftX;
        else
            x = Math::Remap(hiddenStart, cut.TailPenX, cut.EllipsisPenX, cut.EllipsisPenX + cut.EllipsisWidth, x);
    }
}

} // namespace GameEngine
