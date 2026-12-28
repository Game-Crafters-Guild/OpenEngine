#include "Rendering/Text/TextLayout.h"
#include "FontAtlas_Internal.h"
#include <algorithm>

namespace GameEngine
{
namespace Rendering
{
namespace Text
{

namespace
{

// Resolves the UAX #9 paragraph direction of the paragraph containing `targetByte`
// across `runs`, starting after the last '\n' strictly before `targetByte`.
Detail::ParagraphDirection DetectParagraphDirectionAtByte(std::span<const StyledRun> runs, size_t targetByte)
{
    size_t paraStart = 0;
    if (targetByte > 0)
    {
        size_t globalOffset = 0;
        for (const auto& run : runs)
        {
            if (globalOffset >= targetByte)
                break;
            const size_t limit = std::min(run.Text.size(), targetByte - globalOffset);
            if (limit > 0)
            {
                const size_t lastNl = run.Text.rfind('\n', limit - 1);
                if (lastNl != std::string::npos)
                    paraStart = globalOffset + lastNl + 1;
            }
            globalOffset += run.Text.size();
        }
    }

    size_t isolateDepth = 0;
    size_t globalOffset = 0;
    for (const auto& run : runs)
    {
        const size_t runEnd = globalOffset + run.Text.size();
        if (runEnd > paraStart)
        {
            const size_t localStart = paraStart > globalOffset ? (paraStart - globalOffset) : 0;
            const size_t nl = run.Text.find('\n', localStart);
            const size_t localLen = (nl == std::string::npos) ? (run.Text.size() - localStart) : (nl - localStart);
            const std::string_view slice(run.Text.data() + localStart, localLen);
            const Detail::ParagraphDirection detected =
                Detail::DetectStrongParagraphDirectionUtf8(slice, isolateDepth);
            if (detected != Detail::ParagraphDirection::Auto)
                return detected;
            if (nl != std::string::npos)
                break;
        }
        globalOffset = runEnd;
    }
    return Detail::ParagraphDirection::Auto;
}

} // namespace

uint64_t TextLayout::ShapingContextKey(std::string_view text)
{
#if defined(GE_HAVE_HARFBUZZ)
    Detail::HBDirScript properties = Detail::DetectParagraphContextUtf8(text);
    if (properties.script == HB_SCRIPT_INVALID)
        properties = Detail::GuessDirScriptUtf8(text);
    return (static_cast<uint64_t>(properties.script) << 32) | static_cast<uint64_t>(properties.dir);
#else
    return Detail::DetectParagraphRightToLeftUtf8(text) ? 1ull : 0ull;
#endif
}

TextLayout::MultilineShapeResult TextLayout::ShapeMultiline(std::span<const StyledRun> runs,
                                                            float wrapWidth,
                                                            float lineBoxPx,
                                                            WordBreak wordBreak,
                                                            size_t firstByte)
{
    MultilineShapeResult out{};

    // Pack float[4] RGBA into uint32_t with R in the low byte — matches the
    // GPU's unpackRGBA8 (ui_sdf_common.glsl). Earlier this packed ARGB, which
    // swapped R/B channels on screen (e.g. Vector3 field X-axis rendered blue
    // instead of red).
    auto packRgba = [](const float c[4]) -> uint32_t {
        auto clampByte = [](float f) -> uint8_t { return (uint8_t)std::min(255.0f, std::max(0.0f, f * 255.0f + 0.5f)); };
        return  (uint32_t)clampByte(c[0])
             | ((uint32_t)clampByte(c[1]) << 8)
             | ((uint32_t)clampByte(c[2]) << 16)
             | ((uint32_t)clampByte(c[3]) << 24);
    };

    auto lineHForRun = [](const StyledRun* run) -> float {
        if (!run || !run->Font) return 0.0f;
        auto lm = run->Font->GetFontLineMetrics(run->PixelSize);
        return std::max(1.0f, lm.ascender + lm.descender);
    };

    struct ShapedLine
    {
        float Height = 0.0f;
        float Advance = 0.0f;
        size_t GlyphStart = 0;
        size_t GlyphEnd = 0;
        // Baseline in the block's Y-down frame — the same space Glyphs[i].y
        // lives in, so emission can snap the line without re-deriving it.
        float Baseline = 0.0f;
    };

    // Resolve paragraph base direction from the first strong character of the first
    // paragraph for block metrics, and from the paragraph containing `firstByte`
    // for tail shaping so wrapped lines match full-document layout.
    const Detail::ParagraphDirection firstParagraphDir = DetectParagraphDirectionAtByte(runs, 0);
    out.Metrics.isRightToLeft = (firstParagraphDir == Detail::ParagraphDirection::RTL);
    const Detail::ParagraphDirection startParagraphDir =
        (firstByte > 0) ? DetectParagraphDirectionAtByte(runs, firstByte) : firstParagraphDir;
    Detail::ParagraphDirection activeParagraphDir =
        startParagraphDir == Detail::ParagraphDirection::RTL ? Detail::ParagraphDirection::RTL
                                                             : Detail::ParagraphDirection::LTR;

    // Shape a single visual line (list of run segments) and append placements to out.
    // lineY is the top of this line in Y-down coordinates.
    auto shapeLine = [&](const std::vector<StyledRun>& lineRuns, float lineY,
                         Detail::ParagraphDirection baseDir) -> ShapedLine {
        ShapedLine line{};
        line.GlyphStart = out.Glyphs.size();
        float penX = 0.0f;
        // Runs sit on their own font's ascender; the tallest one carries the
        // line's baseline, matching how Height takes the max ascent+descent.
        float maxAscender = 0.0f;
        for (const auto& run : lineRuns)
        {
            if (!run.Font || run.Text.empty()) continue;
            auto* font = const_cast<FontAtlas*>(run.Font);
            FontAtlas::ShapeResult sr;
            uint32_t rgba = packRgba(run.Color);
            font->ShapeTextWithParagraphDirection(run.Text, run.PixelSize, sr, rgba, run.LetterSpacingPx, baseDir);
            if (sr.atlasChanged) out.AtlasChanged = true;
            auto lm = font->GetFontLineMetrics(run.PixelSize);
            line.Height = std::max(line.Height, std::max(1.0f, lm.ascender + lm.descender));
            maxAscender = std::max(maxAscender, lm.ascender);
            for (auto& gp : sr.glyphs)
            {
                gp.x += penX;
                gp.y += lineY;
                out.Glyphs.push_back(gp);
            }
            penX += sr.metrics.width;
        }
        line.GlyphEnd = out.Glyphs.size();
        line.Advance = penX;
        const float halfLeading = HalfLeadingPx(line.Height, lineBoxPx);
        if (halfLeading != 0.0f)
        {
            for (size_t i = line.GlyphStart; i < line.GlyphEnd; ++i)
                out.Glyphs[i].y += halfLeading;
        }
        line.Baseline = lineY + halfLeading + maxAscender;
        return line;
    };

    float curY = 0.0f;

    // No width-based wrapping: split on explicit '\n' only.
    if (wrapWidth <= 0.0f)
    {
        std::vector<StyledRun> lineRuns;
        lineRuns.reserve(16);
        float minLineH = 0.0f;
        size_t lineByteStart = firstByte;

        auto flushLine = [&](size_t lineByteEnd) {
            const ShapedLine line = shapeLine(lineRuns, curY, Detail::ParagraphDirection::Auto);
            const float lineH = std::max(line.Height, std::max(1.0f, minLineH));
            curY += (lineBoxPx > 0.0f) ? lineBoxPx : lineH;
            lineRuns.clear();
            minLineH = 0.0f;
            out.LineCount += 1;
            out.Metrics.width = std::max(out.Metrics.width, line.Advance);
            out.LineBreaks.push_back({lineByteStart, lineByteEnd, line.Advance,
                                      line.GlyphStart, line.GlyphEnd, line.Baseline});
            lineByteStart = lineByteEnd + 1;
        };

        size_t globalOffset = 0;
        for (const auto& run : runs)
        {
            if (!run.Font) { globalOffset += run.Text.size(); continue; }
            if (firstByte > globalOffset && firstByte >= globalOffset + run.Text.size())
            {
                globalOffset += run.Text.size();
                continue;
            }
            size_t start = firstByte > globalOffset
                ? std::min(firstByte - globalOffset, run.Text.size()) : 0;
            while (start <= run.Text.size())
            {
                size_t nl = run.Text.find('\n', start);
                std::string_view seg(run.Text.c_str() + start,
                                     (nl == std::string::npos) ? (run.Text.size() - start) : (nl - start));
                if (!seg.empty())
                {
                    StyledRun r{run.Font, std::string(seg), run.PixelSize,
                                {run.Color[0], run.Color[1], run.Color[2], run.Color[3]}};
                    r.PreferFastAscii = run.PreferFastAscii;
                    lineRuns.push_back(std::move(r));
                }
                minLineH = std::max(minLineH, lineHForRun(&run));
                if (nl == std::string::npos) break;
                flushLine(globalOffset + nl);
                start = nl + 1;
            }
            globalOffset += run.Text.size();
        }
        if (!lineRuns.empty())
            flushLine(globalOffset);
        out.Metrics.height = curY;
        return out;
    }

    // Width-based wrapping: decompose into atoms.
    struct Atom
    {
        const StyledRun* run = nullptr;
        size_t start = 0, end = 0;
        size_t globalStart = 0, globalEnd = 0;
        float advance = 0.0f;
        bool isWhitespace = false;
        bool isNewline = false;
        bool isHyphen = false;
    };

    auto utf8Next = [](std::string_view s, size_t i, uint32_t& outCp) -> size_t {
        if (i >= s.size()) { outCp = 0; return s.size(); }
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { outCp = c; return i + 1; }
        if ((c >> 5) == 0x6 && i + 1 < s.size()) { outCp = ((uint32_t)(c & 0x1F) << 6) | (s[i+1] & 0x3F); return i + 2; }
        if ((c >> 4) == 0xE && i + 2 < s.size()) { outCp = ((uint32_t)(c & 0x0F) << 12) | ((s[i+1] & 0x3F) << 6) | (s[i+2] & 0x3F); return i + 3; }
        if ((c >> 3) == 0x1E && i + 3 < s.size()) { outCp = ((uint32_t)(c & 0x07) << 18) | ((s[i+1] & 0x3F) << 12) | ((s[i+2] & 0x3F) << 6) | (s[i+3] & 0x3F); return i + 4; }
        outCp = c; return i + 1;
    };

    auto isWrapWhitespace = [](uint32_t cp) -> bool { return (cp == ' ' || cp == '\t' || cp == '\r'); };

    // UAX #14 class HY: a break opportunity follows a hyphen-minus, which is
    // why browsers split "well-known" into "well-" / "known". The hyphen stays
    // on the preceding line and, unlike a space, keeps counting toward its
    // width.
    auto isWrapHyphen = [](uint32_t cp) -> bool { return cp == '-'; };

    std::vector<Atom> atoms;
    atoms.reserve(64);
    size_t globalOffset = 0;
    for (const auto& run : runs)
    {
        if (!run.Font) { globalOffset += run.Text.size(); continue; }
        const size_t runStart = firstByte > globalOffset
            ? std::min(firstByte - globalOffset, run.Text.size()) : 0;
        if (runStart == run.Text.size())
        {
            globalOffset += run.Text.size();
            continue;
        }
        auto* font = const_cast<FontAtlas*>(run.Font);
        // Maps the bytes from runStart, shaped as inside the whole run;
        // caretX[k] is the insertion point of byte runStart + k.
        std::vector<float> caretX;
        const bool caretOk = font->BuildCaretMapUtf8(run.Text, run.PixelSize, caretX,
                                                     run.LetterSpacingPx, runStart);
        if (!caretOk || caretX.size() < run.Text.size() - runStart + 1)
        {
            size_t start = runStart;
            while (start <= run.Text.size())
            {
                size_t nl = run.Text.find('\n', start);
                const size_t len = (nl == std::string::npos) ? (run.Text.size() - start) : (nl - start);
                if (len > 0)
                {
                    std::string_view seg(run.Text.c_str() + start, len);
                    float w = font->MeasureUtf8(seg, run.PixelSize, run.LetterSpacingPx).width;
                    atoms.push_back(Atom{&run, start, start + len, globalOffset + start, globalOffset + start + len, w, false, false});
                }
                if (nl == std::string::npos) break;
                atoms.push_back(Atom{&run, nl, nl + 1, globalOffset + nl, globalOffset + nl + 1, 0.0f, false, true});
                start = nl + 1;
            }
            globalOffset += run.Text.size();
            continue;
        }
        size_t i = runStart;
        while (i < run.Text.size())
        {
            uint32_t cp = 0;
            size_t next = utf8Next(run.Text, i, cp);
            if (next <= i) next = i + 1;
            if (run.Text[i] == '\n')
                atoms.push_back(Atom{&run, i, next, globalOffset + i, globalOffset + next, 0.0f, false, true});
            else
            {
                const size_t caretNext = next - runStart;
                float adv = (caretNext < caretX.size()) ? (caretX[caretNext] - caretX[i - runStart]) : 0.0f;
                atoms.push_back(Atom{&run, i, next, globalOffset + i, globalOffset + next, adv,
                                     isWrapWhitespace(cp), false, isWrapHyphen(cp)});
            }
            i = next;
        }
        globalOffset += run.Text.size();
    }

    if (atoms.empty()) return out;

    // Flush a range of atoms as one visual line.
    // emptyBytePos: for empty lines (e.g. consecutive newlines), the global byte offset to use.
    auto flushLineRange = [&](size_t startIdx, size_t endIdx, bool hasAtoms, float fallbackLineH, size_t emptyBytePos = 0) {
        float minLineH = 0.0f;
        if (!hasAtoms)
            minLineH = std::max(1.0f, fallbackLineH);
        else
            for (size_t i = startIdx; i <= endIdx; ++i)
                minLineH = std::max(minLineH, lineHForRun(atoms[i].run));

        size_t gByteStart = emptyBytePos, gByteEnd = emptyBytePos;
        float lineH = 0.0f;
        ShapedLine shaped{};
        float hangWidth = 0.0f;
        if (hasAtoms)
        {
            gByteStart = atoms[startIdx].globalStart;
            gByteEnd = atoms[endIdx].globalEnd;

            // Whitespace the breaker consumed hangs past the wrap point: it is
            // still part of the line's byte range (so caret mapping stays
            // contiguous) but contributes no width, matching CSS.
            size_t contentEndIdx = endIdx + 1;
            while (contentEndIdx > startIdx && atoms[contentEndIdx - 1].isWhitespace)
            {
                --contentEndIdx;
                hangWidth += atoms[contentEndIdx].advance;
            }

            // In an RTL line, logical trailing whitespace reorders to visual x = 0 (UAX #9 L1)
            // and would shift every visible glyph right by +hangWidth; exclude it from shaping
            // so the visible glyphs occupy [0, lineWidth] like LTR lines.
            const bool trimRtlHang =
                activeParagraphDir == Detail::ParagraphDirection::RTL && hangWidth > 0.0f;
            const size_t shapeEndExclusive = trimRtlHang ? contentEndIdx : (endIdx + 1);
            if (trimRtlHang)
                hangWidth = 0.0f;

            std::vector<StyledRun> lineRuns;
            const StyledRun* curRun = nullptr;
            size_t segStart = 0, segEnd = 0;
            auto pushSeg = [&](const StyledRun* run, size_t s, size_t e) {
                if (!run || s >= e) return;
                StyledRun r = *run;
                r.Text.assign(run->Text.data() + s, e - s);
                lineRuns.push_back(std::move(r));
            };
            for (size_t i = startIdx; i < shapeEndExclusive; ++i)
            {
                const auto& atom = atoms[i];
                if (atom.isNewline) continue;
                if (!curRun) { curRun = atom.run; segStart = atom.start; segEnd = atom.end; continue; }
                if (atom.run == curRun && atom.start == segEnd) { segEnd = atom.end; }
                else { pushSeg(curRun, segStart, segEnd); curRun = atom.run; segStart = atom.start; segEnd = atom.end; }
            }
            pushSeg(curRun, segStart, segEnd);
            if (!lineRuns.empty())
            {
                shaped = shapeLine(lineRuns, curY, activeParagraphDir);
                lineH = shaped.Height;
            }
        }
        lineH = std::max(lineH, minLineH);
        curY += (lineBoxPx > 0.0f) ? lineBoxPx : lineH;
        out.LineCount += 1;
        const float lineWidth = std::max(0.0f, shaped.Advance - hangWidth);
        out.Metrics.width = std::max(out.Metrics.width, lineWidth);
        out.LineBreaks.push_back({gByteStart, gByteEnd, lineWidth,
                                  shaped.GlyphStart, shaped.GlyphEnd, shaped.Baseline});
    };

    float lastAtomLineH = 0.0f;
    size_t curStart = 0;
    size_t lastBreak = std::string::npos;
    float curWidth = 0.0f;

    size_t i = 0;
    while (i < atoms.size())
    {
        const Atom& atom = atoms[i];
        float runLineH = lineHForRun(atom.run);
        if (runLineH > 0.0f) lastAtomLineH = runLineH;
        if (atom.isNewline)
        {
            const bool lineHasAtoms = (i > curStart);
            flushLineRange(curStart, lineHasAtoms ? (i - 1) : curStart, lineHasAtoms, lastAtomLineH, atom.globalStart);
            curStart = i + 1; curWidth = 0.0f; lastBreak = std::string::npos; ++i;
            Detail::ParagraphDirection nextDir = Detail::ParagraphDirection::Auto;
            size_t isolateDepth = 0;
            for (size_t j = i; j < atoms.size() && !atoms[j].isNewline; ++j)
            {
                const std::string_view slice(atoms[j].run->Text.data() + atoms[j].start,
                                             atoms[j].end - atoms[j].start);
                const Detail::ParagraphDirection detected =
                    Detail::DetectStrongParagraphDirectionUtf8(slice, isolateDepth);
                if (detected != Detail::ParagraphDirection::Auto)
                {
                    nextDir = detected;
                    break;
                }
            }
            activeParagraphDir =
                nextDir == Detail::ParagraphDirection::RTL ? Detail::ParagraphDirection::RTL
                                                           : Detail::ParagraphDirection::LTR;
            continue;
        }
        const bool hasContent = (curStart < i);
        const float nextWidth = curWidth + atom.advance;
        // Whitespace never overflows a line: it hangs past the wrap width
        // instead of pushing the following word down a line early.
        if (wrapWidth > 0.0f && !atom.isWhitespace && nextWidth > wrapWidth && hasContent)
        {
            if (lastBreak != std::string::npos && lastBreak >= curStart)
            {
                flushLineRange(curStart, lastBreak, true, lastAtomLineH);
                curStart = lastBreak + 1; curWidth = 0.0f; lastBreak = std::string::npos; i = curStart; continue;
            }
            if (wordBreak == WordBreak::BreakAll || wordBreak == WordBreak::BreakWord)
            {
                flushLineRange(curStart, i - 1, true, lastAtomLineH);
                curStart = i; curWidth = 0.0f; lastBreak = std::string::npos; continue;
            }
        }
        curWidth = nextWidth;
        if (atom.isWhitespace || atom.isHyphen || wordBreak == WordBreak::BreakAll) lastBreak = i;
        ++i;
    }
    if (curStart < atoms.size())
        flushLineRange(curStart, atoms.size() - 1, true, lastAtomLineH);

    out.Metrics.height = curY;
    return out;
}

} // namespace Text
} // namespace Rendering
} // namespace GameEngine
