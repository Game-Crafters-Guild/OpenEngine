#pragma once

// Private implementation helpers for FontAtlas.
// This header must only be included by Text module .cpp files (not public headers).

#include "Rendering/Text/FontAtlas.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#if defined(GE_HAVE_FREETYPE)
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_GLYPH_H
#include FT_OUTLINE_H
#include FT_COLOR_H
#include FT_TRUETYPE_TABLES_H
#endif

#if defined(GE_HAVE_HARFBUZZ)
#include <hb.h>
#include <hb-ft.h>
#endif

namespace GameEngine::Rendering::Text
{

namespace Detail
{

enum class ParagraphDirection : uint8_t
{
    Auto = 0, // UAX #9 P2-P3: first strong letter (default LTR)
    LTR = 1,
    RTL = 2,
};

struct ShapedRunSpan
{
    size_t ByteStart = 0;
    size_t ByteEnd = 0;
    uint8_t Level = 0; // even = LTR, odd = RTL
#if defined(GE_HAVE_HARFBUZZ)
    hb_script_t Script = HB_SCRIPT_INVALID;
#endif
};

struct BidiRunLayout
{
    std::vector<ShapedRunSpan> LogicalRuns; // partitions [0, utf8.size()) in logical byte order
    std::vector<size_t> VisualOrder;        // indices into LogicalRuns in visual left-to-right order
    bool IsRightToLeft = false;             // resolved paragraph base direction (UAX #9 P2-P3)
#if defined(GE_HAVE_HARFBUZZ)
    hb_script_t FirstStrongScript = HB_SCRIPT_INVALID;
#endif

    void Clear()
    {
        LogicalRuns.clear();
        VisualOrder.clear();
        IsRightToLeft = false;
#if defined(GE_HAVE_HARFBUZZ)
        FirstStrongScript = HB_SCRIPT_INVALID;
#endif
    }
};

// Releases thread-local BiDi scratch after inputs exceeding 16,384 code points (re-allocates on next call); smaller inputs retain capacity for zero steady-state allocations.
inline constexpr size_t kMaxRetainedScratchCapacity = 16384;

template <typename T>
inline void TrimScratchVector(std::vector<T>& v)
{
    if (v.capacity() > kMaxRetainedScratchCapacity)
        std::vector<T>().swap(v);
    else
        v.clear();
}

inline void TrimBidiRunLayout(BidiRunLayout& layout)
{
    TrimScratchVector(layout.LogicalRuns);
    TrimScratchVector(layout.VisualOrder);
    layout.IsRightToLeft = false;
#if defined(GE_HAVE_HARFBUZZ)
    layout.FirstStrongScript = HB_SCRIPT_INVALID;
#endif
}

struct ScopedBidiRunTrim
{
    BidiRunLayout& Layout;
    ~ScopedBidiRunTrim() { TrimBidiRunLayout(Layout); }
};

// One code point decoded from UTF-8. An invalid byte decodes as U+FFFD with a length of 1.
struct DecodedCodePoint
{
    char32_t Value = 0;
    size_t ByteLength = 0;
};

// Decodes the code point that starts at byteOffset.
DecodedCodePoint DecodeCodePointUtf8(std::string_view utf8, size_t byteOffset);

// True for a Unicode Default_Ignorable_Code_Point (joiners, variation selectors,
// the byte order mark, the soft hyphen, the directional marks and controls).
bool IsDefaultIgnorableCodePoint(char32_t codePoint);

// True for a Unicode Default_Ignorable_Code_Point that HarfBuzz hides unconditionally with zero
// advance, excluding the Hangul fillers and shorthand controls that faces can map as glyphs.
bool IsHiddenByShaperCodePoint(char32_t codePoint);

// True when a code point draws nothing where its face has no glyph for it: a default-ignorable
// code point, a line or paragraph separator (Zl, Zp), tab, line feed or carriage return.
// Other code points, other control characters included (CSS Text 3), draw the missing-glyph box.
bool IsInvisibleCodePoint(char32_t codePoint);

// Detects the paragraph base direction (UAX #9 P2-P3) from the first strong character,
// carrying isolate nesting depth across consecutive slices of the same paragraph.
// Returns ParagraphDirection::Auto when no strong character is present.
ParagraphDirection DetectStrongParagraphDirectionUtf8(std::string_view utf8, size_t& ioIsolateDepth);

// Detects the paragraph base direction (UAX #9 P2-P3) from the first strong character.
// Returns ParagraphDirection::Auto when no strong character is present.
inline ParagraphDirection DetectStrongParagraphDirectionUtf8(std::string_view utf8)
{
    size_t isolateDepth = 0;
    return DetectStrongParagraphDirectionUtf8(utf8, isolateDepth);
}

// Detects whether the paragraph base direction (UAX #9 P2-P3) is right-to-left.
inline bool DetectParagraphRightToLeftUtf8(std::string_view utf8)
{
    return DetectStrongParagraphDirectionUtf8(utf8) == ParagraphDirection::RTL;
}

// Resolves UTF-8 text into same-direction, same-script runs in logical order and
// UAX #9 L2 visual left-to-right order. Reuses `out` storage after warmup.
void ResolveBidiRunsUtf8(std::string_view utf8, BidiRunLayout& out,
                         ParagraphDirection baseDirection = ParagraphDirection::Auto);

#if defined(GE_HAVE_HARFBUZZ)
struct HBDirScript
{
    hb_direction_t dir;
    hb_script_t script;
    const char* lang;
};

// Reusable thread-local HarfBuzz buffer — avoids per-call heap churn.
// Used by MeasureUtf8, BuildCaretMapUtf8, and ShapeText.
inline hb_buffer_t* GetThreadLocalHBBuffer()
{
    static thread_local hb_buffer_t* s_HbBuf = nullptr;
    if (!s_HbBuf)
        s_HbBuf = hb_buffer_create();
    hb_buffer_clear_contents(s_HbBuf);
    return s_HbBuf;
}

// HarfBuzz's guess over the whole string, for text with no strong letter.
// Uses the thread-local buffer, so call it before filling that buffer.
inline HBDirScript GuessDirScriptUtf8(std::string_view s)
{
    hb_buffer_t* buffer = GetThreadLocalHBBuffer();
    hb_buffer_add_utf8(buffer, s.data(), static_cast<int>(s.size()), 0, static_cast<int>(s.size()));
    hb_buffer_guess_segment_properties(buffer);
    return {hb_buffer_get_direction(buffer), hb_buffer_get_script(buffer), nullptr};
}

// Detects the paragraph direction and first strong script (UAX #9 P2-P3) for
// shaping-context invalidation. Falls back to HB_SCRIPT_INVALID when no strong
// character is present.
HBDirScript DetectParagraphContextUtf8(std::string_view s);

// Applies a resolved BiDi run's direction, script, and language to a populated
// HarfBuzz buffer. Preserves the run's direction when HarfBuzz guesses script
// for neutral-only runs.
inline void ConfigureHBBufferForRun(hb_buffer_t* buffer, const ShapedRunSpan& run)
{
    const hb_direction_t dir = (run.Level & 1u) != 0 ? HB_DIRECTION_RTL : HB_DIRECTION_LTR;
    hb_buffer_set_direction(buffer, dir);
    if (run.Script != HB_SCRIPT_INVALID &&
        run.Script != HB_SCRIPT_COMMON &&
        run.Script != HB_SCRIPT_INHERITED &&
        run.Script != HB_SCRIPT_UNKNOWN)
    {
        hb_buffer_set_script(buffer, run.Script);
        const char* lang = nullptr;
        if (run.Script == HB_SCRIPT_HEBREW)
            lang = "he";
        else if (run.Script == HB_SCRIPT_ARABIC)
            lang = "ar";
        else if (run.Script == HB_SCRIPT_LATIN)
            lang = "en";
        hb_buffer_set_language(buffer, lang ? hb_language_from_string(lang, -1)
                                            : hb_language_get_default());
    }
    else
    {
        hb_buffer_guess_segment_properties(buffer);
    }
}

// Optional ligatures must not survive non-zero letter-spacing (CSS Text 3
// 8.2): tracking a ligated pair would space the fused glyph as one cluster and
// make the tracking of a word depend on which letter pairs happen to ligate.
// Blink drops the common and contextual ligature features; Chrome's tracked
// "fi" at 16px/2px is then exactly the DE-LIGATED width plus 2 x spacing
// (9.4375 + 4 = 13.4375, measured), never the ligated width plus spacing.
// Discretionary and historical ligatures are off by default in HarfBuzz, so
// liga + clig is the whole optional set this engine can turn on.
inline unsigned LetterSpacingFeatures(float letterSpacingPx, hb_feature_t (&out)[2])
{
    if (letterSpacingPx == 0.0f)
        return 0;
    out[0] = {HB_TAG('l', 'i', 'g', 'a'), 0, HB_FEATURE_GLOBAL_START, HB_FEATURE_GLOBAL_END};
    out[1] = {HB_TAG('c', 'l', 'i', 'g'), 0, HB_FEATURE_GLOBAL_START, HB_FEATURE_GLOBAL_END};
    return 2;
}
#endif

} // namespace Detail

// Shaped-width LRU: (utf8 hash, atlas px, ligature arm) → atlas-space advance
// width plus the run's cluster count. Widths are cached WITHOUT the spacing
// itself: letter-spacing is a per-request scalar applied as clusterCount x
// spacing on top of the cached width, so one entry serves every spacing of the
// same arm.
// Two arms, not one: non-zero spacing suppresses optional ligatures
// (Detail::LetterSpacingFeatures), which changes the glyph run and therefore
// both the cached width and the cluster count. The key carries that bit so a
// tracked measure can never be served the ligated width, or the reverse.
// Populated by the primary face's measure entry points; a repeat measure of the
// same (text, atlas px, arm) skips shaping. Internally locked (the cache
// outlives element destruction and serves per-word wrap measures); the critical
// section is a hash probe, orders of magnitude below the shaping it replaces.
struct ShapedWidthCache
{
    struct Entry
    {
        float WidthAtlas = 0.0f;
        uint32_t ClusterCount = 0; // typographic clusters in the shaped run
        bool IsRightToLeft = false;
        uint64_t LastUse = 0;
    };
    std::mutex Mutex;
    std::unordered_map<uint64_t, Entry> Map;
    uint64_t UseCounter = 0;
};

// FNV-1a 64 over the text bytes, mixed with the atlas pixel size the width was
// shaped at and the ligature arm it was shaped in.
inline uint64_t ShapedWidthKey(std::string_view utf8, unsigned atlasPx, bool ligaturesSuppressed)
{
    uint64_t h = 14695981039346656037ull;
    for (unsigned char c : utf8)
    {
        h ^= c;
        h *= 1099511628211ull;
    }
    h ^= (uint64_t)atlasPx * 0x9E3779B97F4A7C15ull;
    if (ligaturesSuppressed)
        h ^= 0xD6E8FEB86659FD93ull;
    return h;
}

inline bool ShapedWidthLookup(ShapedWidthCache& cache, uint64_t key, float& outWidthAtlas,
                              uint32_t& outClusterCount, bool& outIsRightToLeft)
{
    std::lock_guard<std::mutex> lock(cache.Mutex);
    auto it = cache.Map.find(key);
    if (it == cache.Map.end())
        return false;
    it->second.LastUse = ++cache.UseCounter;
    outWidthAtlas = it->second.WidthAtlas;
    outClusterCount = it->second.ClusterCount;
    outIsRightToLeft = it->second.IsRightToLeft;
    return true;
}

inline void ShapedWidthInsert(ShapedWidthCache& cache, uint64_t key, float widthAtlas,
                              uint32_t clusterCount, bool isRightToLeft)
{
    constexpr size_t kCapacity = 4096;
    std::lock_guard<std::mutex> lock(cache.Mutex);
    cache.Map[key] = {widthAtlas, clusterCount, isRightToLeft, ++cache.UseCounter};
    if (cache.Map.size() <= kCapacity)
        return;
    // Evict the least-recently-used quarter in one sweep — amortizes the
    // O(n) scan instead of paying an ordering structure on every hit.
    std::vector<uint64_t> uses;
    uses.reserve(cache.Map.size());
    for (const auto& [k, e] : cache.Map)
        uses.push_back(e.LastUse);
    auto nth = uses.begin() + uses.size() / 4;
    std::nth_element(uses.begin(), nth, uses.end());
    const uint64_t cutoff = *nth;
    for (auto it = cache.Map.begin(); it != cache.Map.end();)
    {
        if (it->second.LastUse <= cutoff)
            it = cache.Map.erase(it);
        else
            ++it;
    }
}

// Whole-pixel size used only when allocating an atlas without an existing
// raster size. Layout geometry, advances and carets retain fractional pixels.
inline unsigned RasterPixelSize(float pixelSize)
{
    return static_cast<unsigned>(std::max(1.0f, pixelSize));
}

// The glyph id of a code point that draws nothing (Detail::IsInvisibleCodePoint).
// It keeps the advance it was shaped with. Glyph id 0 draws the missing-glyph box.
inline constexpr uint32_t kHiddenGlyphId = 0xFFFFFFFFu;

#if defined(GE_HAVE_FREETYPE)
namespace Detail
{
// Fallback advance in em for the missing-glyph box when a face gives glyph 0 no advance.
// Half an em: the box's hole and the gap to a neighbor box stay wider than the text filter's edge ramp at 11 px.
inline constexpr float kMissingGlyphFallbackAdvanceEm = 0.5f;

// The face's own unscaled advance for glyph 0 in font units when positive, or 0 when `face`
// is null, FT_Get_Advance fails, or glyph 0 has no positive advance.
float FaceMissingGlyphAdvanceUnits(FT_Face face);

// The missing-glyph box's advance in font units: the face's own advance for glyph 0 when
// positive, otherwise kMissingGlyphFallbackAdvanceEm em. Zero only when `face` is null or
// has no em size.
float MissingGlyphAdvanceUnits(FT_Face face);

// The fallback advance in atlas pixels for a visible missing glyph whose face gives glyph 0
// no advance at its active pixel size. Zero when `face` is null, unsized, or has no em size.
inline float MissingGlyphFallbackAdvanceAtlas(FT_Face face)
{
    if (!face || !face->size || face->units_per_EM == 0)
        return 0.0f;
    return kMissingGlyphFallbackAdvanceEm * static_cast<float>(face->size->metrics.x_ppem);
}

// Effective advance in atlas pixels for a resolved glyph id: a visible missing glyph
// (glyphId == 0, not kHiddenGlyphId) with non-positive advance takes the fallback advance
// only when the face's own glyph 0 has no positive advance.
inline float ResolveMissingGlyphAdvanceAtlas(FT_Face face, uint32_t glyphId, float advanceAtlas)
{
    if (glyphId != 0u || advanceAtlas > 0.0f || !face)
        return advanceAtlas;
    if (FaceMissingGlyphAdvanceUnits(face) > 0.0f)
        return advanceAtlas;
    return MissingGlyphFallbackAdvanceAtlas(face);
}

#if defined(GE_HAVE_HARFBUZZ)
// Resolved glyph id for one HarfBuzz-shaped glyph: glyph 0 of an invisible code point
// becomes kHiddenGlyphId so controls and separators the face lacks draw nothing.
// `bufferUtf8` must be the exact string view passed to hb_buffer_add_utf8.
inline uint32_t ShapedGlyphId(std::string_view bufferUtf8, const hb_glyph_info_t& info)
{
    if (info.codepoint == 0u &&
        IsInvisibleCodePoint(DecodeCodePointUtf8(bufferUtf8, info.cluster).Value))
        return kHiddenGlyphId;
    return info.codepoint;
}

// Advance in atlas pixels for one HarfBuzz-shaped glyph. `bufferUtf8` is the exact string
// view given to hb_buffer_add_utf8. A visible missing glyph (ShapedGlyphId(...) == 0) takes
// MissingGlyphFallbackAdvanceAtlas(face) only when the face gives glyph 0 no positive advance.
inline float ShapedGlyphAdvanceAtlas(FT_Face face, std::string_view bufferUtf8,
                                     const hb_glyph_info_t& info,
                                     const hb_glyph_position_t& pos)
{
    const float advanceAtlas = static_cast<float>(pos.x_advance) / 64.0f;
    if (info.codepoint != 0u || advanceAtlas > 0.0f)
        return advanceAtlas;
    return ResolveMissingGlyphAdvanceAtlas(face, ShapedGlyphId(bufferUtf8, info), advanceAtlas);
}
#endif

// A glyph looked up without a shaper: one glyph for each code point.
struct UnshapedGlyph
{
    uint32_t GlyphId = 0;
    float AdvanceAtlas = 0.0f; // atlas-size pixels, without letter-spacing
};

// The face's glyph and advance for one code point, with no HarfBuzz font, hidden as HarfBuzz
// hides it: a shaper-hidden default-ignorable code point has no advance, a space the face lacks
// has a space's advance, and another invisible code point the face lacks has the advance of glyph 0.
// A visible missing code point takes MissingGlyphFallbackAdvanceAtlas(face) when glyph 0 has no advance.
UnshapedGlyph LookUpGlyphWithoutShaper(FT_Face face, char32_t codePoint);

// The missing-glyph box as an outline in font units: two rectangles, the outer one clockwise
// and the inner one counter-clockwise, so the stroke between them fills under both fill rules.
struct MissingGlyphBoxOutline
{
    std::array<FT_Vector, 8> Points{};
    std::array<std::remove_pointer_t<decltype(FT_Outline::tags)>, 8> Tags{};
    std::array<std::remove_pointer_t<decltype(FT_Outline::contours)>, 2> Contours{};
    FT_Outline Outline{};
};

// Fills `box` with the missing-glyph box of `face` at MissingGlyphAdvanceUnits(face). Returns
// false only when `face` is null or has no em size. `box` must not move after the call.
bool BuildMissingGlyphBoxOutline(FT_Face face, MissingGlyphBoxOutline& box);
} // namespace Detail
#endif

// Output of text shaping: glyph IDs and per-glyph positioning.
// Used internally by ShapeGlyphs(), consumed by ShapeText().
struct ShapingOutput
{
    std::vector<uint32_t> glyphIds; // face glyph ids, 0 for the missing-glyph box, or kHiddenGlyphId
    std::vector<float> xAdv;  // x advance per glyph (atlas-size pixels)
    std::vector<float> xOff;  // x offset per glyph (atlas-size pixels)
    std::vector<float> yOff;  // y offset per glyph (atlas-size pixels)
    bool isRTL = false;

    void Clear()
    {
        glyphIds.clear();
        xAdv.clear();
        xOff.clear();
        yOff.clear();
        isRTL = false;
    }

    void Reserve(size_t n)
    {
        glyphIds.reserve(n);
        xAdv.reserve(n);
        xOff.reserve(n);
        yOff.reserve(n);
    }
};

#if defined(GE_HAVE_FREETYPE)
namespace Detail
{
// Shapes text with no HarfBuzz font: one glyph for each code point, in logical
// order, from LookUpGlyphWithoutShaper. lsAtlas (letter-spacing in atlas pixels)
// goes after each code point. Appends to `out`.
void ShapeCodePointsWithoutShaper(FT_Face face, std::string_view utf8, float lsAtlas, ShapingOutput& out);
} // namespace Detail
#endif

namespace Detail
{
struct FontAtlasTestAccess
{
#if defined(GE_HAVE_FREETYPE)
    // The atlas's face, sized at its atlas pixel size.
    static FT_Face Face(FontAtlas& atlas) { return atlas.m_FtFace.Face(); }
#endif

    static float ShapeGlyphs(FontAtlas& atlas, std::string_view utf8, float pixelSize,
                             ShapingOutput& out, float letterSpacingPx = 0.0f,
                             ParagraphDirection paragraphDirection = ParagraphDirection::Auto)
    {
        return atlas.ShapeGlyphs(utf8, pixelSize, out, letterSpacingPx, paragraphDirection);
    }
};
} // namespace Detail

} // namespace GameEngine::Rendering::Text


