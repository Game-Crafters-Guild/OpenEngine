#include "FontAtlas_Internal.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Platform/Shell.h"
#include "Rendering/Text/FontAtlas.h"
#include "Rendering/Text/TextLayout.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <thread>
#include <gtest/gtest.h>

using GameEngine::Rendering::Text::FontAtlas;

static std::string FindFallbackFont()
{
    return (GameEngine::Platform::GetExecutablePath().parent_path() /
            "TestData/Text/Roboto-Regular.ttf").string();
}

static bool LoadFontBytes(const std::string& path, std::vector<uint8_t>& out)
{
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return false;
    f.seekg(0, std::ios::end);
    auto sz = f.tellg();
    f.seekg(0, std::ios::beg);
    out.resize((size_t)sz);
    f.read(reinterpret_cast<char*>(out.data()), sz);
    return true;
}

TEST(FontAtlasShapingTests, KerningReducesSpacingForAV)
{
    FontAtlas fa;
    auto font = FindFallbackFont();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    auto mA = fa.MeasureUtf8("A", 48);
    auto mV = fa.MeasureUtf8("V", 48);
    auto mAV = fa.MeasureUtf8("AV", 48);

    EXPECT_LE(mAV.width, mA.width + mV.width + 1.0f);
}

TEST(FontAtlasShapingTests, LigatureMayReduceGlyphCountForFFI)
{
    FontAtlas fa;
    auto font = FindFallbackFont();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    FontAtlas::ShapeResult result;
    fa.ShapeText("ffi", 48, result);
    EXPECT_LE(result.glyphs.size(), (size_t)3);
    EXPECT_GT(result.glyphs.size(), 0u);
}

TEST(FontAtlasShapingTests, ArabicRTLProducesGlyphs)
{
    FontAtlas fa;
    auto font = (GameEngine::Platform::GetExecutablePath().parent_path() /
                 "TestData/Text/NotoSansArabic-Regular.ttf").string();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    const char* arabic = "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xD8\xA8\xD8\xA7\xD9\x84\xD8\xB9\xD8\xA7\xD9\x84\xD9\x85";
    FontAtlas::ShapeResult result;
    fa.ShapeText(arabic, 48, result);
    EXPECT_GT(result.glyphs.size(), 0u);
}

TEST(FontAtlasShapingTests, LineMetricsStayInLockstepWithMeasureUtf8)
{
    FontAtlas fa;
    auto font = FindFallbackFont();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    // Render sizes are float px: the text stack measures at the fractional
    // device size rather than a rounded integer.
    const float kRenderSizes[] = {10.0f, 14.0f, 24.0f, 32.0f};
    const char* text = "0.000";

    for (float pixelSize : kRenderSizes)
    {
        auto metrics = fa.MeasureUtf8(text, pixelSize);
        auto lm = fa.GetFontLineMetrics(pixelSize);

        EXPECT_GT(metrics.ascender, 0.0f);
        EXPECT_GT(metrics.descender, 0.0f);
        EXPECT_GT(lm.ascender, 0.0f);
        EXPECT_GT(lm.descender, 0.0f);

        const float kEps = 1.0f;
        EXPECT_NEAR(metrics.ascender, lm.ascender, kEps);
        EXPECT_NEAR(metrics.descender, lm.descender, kEps);
        EXPECT_NEAR(metrics.baseline, lm.ascender, kEps);
    }
}

// Caret positions are compared only against the advance total, never against glyph ink:
// the two are not comparable in either direction. GlyphPlacement.x/.width is the rendered
// quad (screen-space, bearing included), while metrics.width and caretXByByte accumulate
// advances, so the gap between them is the trailing glyph's right side bearing -- a
// quantity a font is free to give either sign. On segoeui, ink falls 1.13px short of
// advance for the "0.000 gp" below at 24px (the trailing p has positive bearing), yet
// overhangs it by 0.72px for "f" at 48px; the overhang holds for every font
// FindFallbackFont can pick on Windows (arial 1.66px, verdana 1.55px at 48px) and reaches
// 9.27px on timesi. Whichever direction is asserted, some string and font pair falsifies it.
TEST(FontAtlasShapingTests, CaretMapAlignsWithMetrics)
{
    FontAtlas fa;
    auto font = FindFallbackFont();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    const float kPixelSize = 24.0f;
    const char* text = "0.000 gp";

    auto measure = fa.MeasureText(text, kPixelSize);
    FontAtlas::ShapeResult shaped;
    fa.ShapeText(text, kPixelSize, shaped);

    ASSERT_GT(shaped.glyphs.size(), 0u);
    ASSERT_FALSE(measure.caretXByByte.empty());

    const auto& caret = measure.caretXByByte;
    for (size_t i = 1; i < caret.size(); ++i)
    {
        EXPECT_LE(caret[i - 1], caret[i] + 1e-4f);
    }

    const float kWidthEps = 0.5f;
    EXPECT_NEAR(measure.metrics.width, caret.back(), kWidthEps);
}

#if defined(GE_HAVE_FREETYPE)
// Glyph metrics in font units, read straight from FreeType with the same
// convention the Slug bounds are built from (FT_LOAD_NO_SCALE, unhinted) — but
// read independently of ShapeText, so an expected placement never derives from
// the placement under test.
struct FontUnitGlyphMetrics
{
    long BearingX = 0; // ink xMin
    long Width = 0;    // ink xMax - xMin
    long Advance = 0;
    long InkRight() const { return BearingX + Width; }
    long Rsb() const { return Advance - InkRight(); } // right side bearing; either sign
};

static bool ReadFontUnitMetrics(FT_Face face, uint32_t codepoint, FontUnitGlyphMetrics& out)
{
    const FT_UInt gid = FT_Get_Char_Index(face, (FT_ULong)codepoint);
    if (gid == 0)
        return false;
    if (FT_Load_Glyph(face, gid, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP) != 0)
        return false;
    out.BearingX = (long)face->glyph->metrics.horiBearingX;
    out.Width = (long)face->glyph->metrics.width;
    out.Advance = (long)face->glyph->metrics.horiAdvance;
    return true;
}
#endif

// The ink-quad/advance relation that IS invariant, per glyph: the ink quad sits
// at the glyph's caret position plus its bearing. In render pixels, with
// S = rasterPpem / unitsPerEm and rsb = advance - (bearingX + width):
//   inkLeft  == caret + bearingX * S
//   inkRight == caret + (advance - rsb) * S
// so |inkRight - caretEnd| is bounded by the glyph's own |rsb|, never by a
// tuned constant. Expected values come from FreeType font-unit metrics
// (FontUnitGlyphMetrics above); kerning cancels because ink placement never
// reads the advance. kPlacementTolPx covers float rounding only: caret map and
// pen accumulate the same 26.6 advances from the same hb_font, and the
// atlas-to-render scales include fractional sizes. The
// smallest |rsb| in this population is two orders of magnitude above it.
//
// The fonts are chosen so BOTH rsb signs are present ('f' overhangs its
// advance in every candidate; digits and 'p' leave a positive gap) — with one
// sign the bound could never fail in the direction ink-vs-advance comparisons
// historically got wrong, and the test would be vacuous.
TEST(FontAtlasShapingTests, GlyphPlacementSitsAtCaretPlusBearing)
{
#if !defined(GE_HAVE_FREETYPE)
    GTEST_SKIP() << "FreeType not available";
#else
    using GameEngine::Rendering::Text::FreeTypeFace;
    using GameEngine::Rendering::Text::FreeTypeLib;

    const std::string fontsDir = (GameEngine::Platform::GetExecutablePath().parent_path() /
                                  "TestData/Text").string() + "/";
    const char* kFontCandidates[] = {"Roboto-Regular.ttf", "Roboto-Italic.ttf"};

    const unsigned kAtlasPixelSize = 48;
    const float kRenderSizes[] = {24.0f, 24.5f, 37.25f, 48.0f};
    // ASCII and ligature-free (no f+f/i/l pairs), so glyphs map 1:1 to
    // non-space chars; "AV To" adds kerning pairs to stress caret agreement.
    const char* kFixtures[] = {"0.000 gp", "f", "AV To"};
    const float kPlacementTolPx = 1e-3f;

    bool sawNegativeRsb = false;
    bool sawPositiveRsb = false;
    int fontsLoaded = 0;

    for (const char* fontFile : kFontCandidates)
    {
        const std::string path = fontsDir + fontFile;
        if (!std::filesystem::exists(path))
            continue;
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFontBytes(path, bytes));
        FontAtlas fa;
        ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), kAtlasPixelSize));
        ++fontsLoaded;

        FreeTypeLib refLib;
        ASSERT_TRUE(refLib.Init());
        FreeTypeFace refFace;
        ASSERT_TRUE(refFace.NewMemoryFace(refLib.Lib(), bytes.data(), bytes.size()));
        ASSERT_GT(refFace.Face()->units_per_EM, 0);
        const double upem = (double)refFace.Face()->units_per_EM;

        for (float pixelSize : kRenderSizes)
        {
            // Quad geometry follows the fractional render size.
            const double S = (double)pixelSize / upem;

            int negCount = 0, posCount = 0;
            double rsbMinPx = 0.0, rsbMaxPx = 0.0;
            char rsbMinChar = ' ', rsbMaxChar = ' ';
            double maxAbsDeltaPx = 0.0;

            for (const char* text : kFixtures)
            {
                SCOPED_TRACE(std::string(fontFile) + " @" +
                             std::to_string((int)pixelSize) + "px \"" + text + "\"");
                auto measure = fa.MeasureText(text, pixelSize);
                FontAtlas::ShapeResult shaped;
                fa.ShapeText(text, pixelSize, shaped);

                const std::string_view sv(text);
                ASSERT_EQ(measure.caretXByByte.size(), sv.size() + 1);

                // One quad per non-space char: ShapeText emits no quad for
                // whitespace, and these fixtures shape without substitutions.
                // A mismatch here means a ligature or missing glyph, which
                // would break the quad-to-caret mapping below.
                std::vector<size_t> quadByteIndex;
                for (size_t b = 0; b < sv.size(); ++b)
                {
                    if (sv[b] != ' ')
                        quadByteIndex.push_back(b);
                }
                ASSERT_EQ(shaped.glyphs.size(), quadByteIndex.size());

                for (size_t k = 0; k < shaped.glyphs.size(); ++k)
                {
                    const auto& gp = shaped.glyphs[k];
                    const size_t b = quadByteIndex[k];
                    const char ch = sv[b];
                    FontUnitGlyphMetrics fu;
                    ASSERT_TRUE(ReadFontUnitMetrics(refFace.Face(), (uint32_t)(unsigned char)ch, fu));

                    const long rsb = fu.Rsb();
                    const double caret = measure.caretXByByte[b];
                    const double predictedLeft = caret + fu.BearingX * S;
                    const double predictedRight = caret + (fu.Advance - rsb) * S;
                    EXPECT_NEAR(gp.x, predictedLeft, kPlacementTolPx) << "glyph '" << ch << "'";
                    EXPECT_NEAR(gp.x + gp.width, predictedRight, kPlacementTolPx)
                        << "glyph '" << ch << "'";

                    const double deltaLeft = std::abs(gp.x - predictedLeft);
                    const double deltaRight = std::abs((gp.x + gp.width) - predictedRight);
                    maxAbsDeltaPx = std::max({maxAbsDeltaPx, deltaLeft, deltaRight});

                    const double rsbPx = rsb * S;
                    if (rsb < 0)
                        ++negCount;
                    else if (rsb > 0)
                        ++posCount;
                    sawNegativeRsb = sawNegativeRsb || rsb < 0;
                    sawPositiveRsb = sawPositiveRsb || rsb > 0;
                    if (rsbPx < rsbMinPx)
                    {
                        rsbMinPx = rsbPx;
                        rsbMinChar = ch;
                    }
                    if (rsbPx > rsbMaxPx)
                    {
                        rsbMaxPx = rsbPx;
                        rsbMaxChar = ch;
                    }
                }
            }
            std::printf("[ rsb      ] %-12s @%2.0fpx  neg=%d pos=%d  min=%+.4fpx('%c') "
                        "max=%+.4fpx('%c')  maxAbsDelta=%.6fpx\n",
                        fontFile, pixelSize, negCount, posCount, rsbMinPx, rsbMinChar,
                        rsbMaxPx, rsbMaxChar, maxAbsDeltaPx);
        }
    }
    ASSERT_GT(fontsLoaded, 0);
    EXPECT_TRUE(sawNegativeRsb) << "no negative right-side-bearing glyph measured";
    EXPECT_TRUE(sawPositiveRsb) << "no positive right-side-bearing glyph measured";
#endif
}

TEST(FontAtlasShapingTests, MixedGreekAndHebrewShapesLtrWithPositiveGlyphX)
{
    FontAtlas fa;
    auto font = FindFallbackFont();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    // "Ωδ-" pure LTR reference vs "Ωδ-אב" (Greek omega, Greek delta, hyphen, Hebrew alef, Hebrew bet).
    const char* greekPrefix = "\xCE\xA9\xCE\xB4-";
    const char* greekHebrew = "\xCE\xA9\xCE\xB4-\xD7\x90\xD7\x91";
    const char* greekHebrewScene = "\xCE\xA9\xD7\x90.scene";
    const char* cyrillicPrefix = "\xD0\x94\xD0\xB1-";
    const char* cyrillicHebrew = "\xD0\x94\xD0\xB1-\xD7\x90\xD7\x91";

    FontAtlas::ShapeResult refGreek;
    fa.ShapeText(greekPrefix, 24.0f, refGreek);
    ASSERT_EQ(refGreek.glyphs.size(), 3u);

    // Roboto has no Hebrew letter: each one draws the missing-glyph box after the LTR prefix.
    FontAtlas::ShapeResult mixedGreek;
    fa.ShapeText(greekHebrew, 24.0f, mixedGreek);
    EXPECT_FALSE(mixedGreek.metrics.isRightToLeft);
    ASSERT_EQ(mixedGreek.glyphs.size(), 5u);
    for (size_t i = 0; i < 3; ++i)
    {
        EXPECT_NEAR(mixedGreek.glyphs[i].x, refGreek.glyphs[i].x, 0.5f)
            << "glyph " << i << " must keep LTR Greek order and positive pen placement";
        EXPECT_NEAR(mixedGreek.glyphs[i].width, refGreek.glyphs[i].width, 0.5f)
            << "glyph " << i << " must match LTR Greek glyph (not reversed)";
        EXPECT_GE(mixedGreek.glyphs[i].x, -1.0f);
        EXPECT_LE(mixedGreek.glyphs[i].x + mixedGreek.glyphs[i].width, mixedGreek.metrics.width + 1.0f);
    }
    EXPECT_LT(mixedGreek.glyphs[0].x, mixedGreek.glyphs[1].x);
    EXPECT_LT(mixedGreek.glyphs[1].x, mixedGreek.glyphs[2].x);

    FontAtlas::ShapeResult mixedScene;
    fa.ShapeText(greekHebrewScene, 24.0f, mixedScene);
    EXPECT_FALSE(mixedScene.metrics.isRightToLeft);
    ASSERT_EQ(mixedScene.glyphs.size(), 8u); // Ω + the box for alef + ".scene"
    EXPECT_NEAR(mixedScene.glyphs[0].x, refGreek.glyphs[0].x, 0.5f);
    for (size_t i = 0; i < mixedScene.glyphs.size(); ++i)
    {
        EXPECT_GE(mixedScene.glyphs[i].x, -1.0f);
        EXPECT_LE(mixedScene.glyphs[i].x + mixedScene.glyphs[i].width, mixedScene.metrics.width + 1.0f);
        if (i > 0)
            EXPECT_GT(mixedScene.glyphs[i].x, mixedScene.glyphs[i - 1].x);
    }

    FontAtlas::ShapeResult refCyrillic;
    fa.ShapeText(cyrillicPrefix, 24.0f, refCyrillic);
    ASSERT_EQ(refCyrillic.glyphs.size(), 3u);

    FontAtlas::ShapeResult mixedCyrillic;
    fa.ShapeText(cyrillicHebrew, 24.0f, mixedCyrillic);
    EXPECT_FALSE(mixedCyrillic.metrics.isRightToLeft);
    ASSERT_EQ(mixedCyrillic.glyphs.size(), 5u);
    for (size_t i = 0; i < 3; ++i)
    {
        EXPECT_NEAR(mixedCyrillic.glyphs[i].x, refCyrillic.glyphs[i].x, 0.5f);
        EXPECT_NEAR(mixedCyrillic.glyphs[i].width, refCyrillic.glyphs[i].width, 0.5f);
        EXPECT_GE(mixedCyrillic.glyphs[i].x, -1.0f);
    }

    // Neutral-only text defaults to LTR (UAX #9 P3); pure Hebrew is RTL.
    EXPECT_FALSE(fa.MeasureUtf8("123-456", 24.0f).isRightToLeft);
    EXPECT_TRUE(fa.MeasureUtf8("\xD7\x90\xD7\x91\xD7\x92", 24.0f).isRightToLeft);
}

TEST(FontAtlasShapingTests, PureArabicRtlRunSitsInPositiveAdvanceBox)
{
    FontAtlas fa;
    auto font = (GameEngine::Platform::GetExecutablePath().parent_path() /
                 "TestData/Text/NotoSansArabic-Regular.ttf").string();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    const char* arabic = "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 \xD8\xA8\xD8\xA7\xD9\x84\xD8\xB9\xD8\xA7\xD9\x84\xD9\x85";
    FontAtlas::ShapeResult result;
    fa.ShapeText(arabic, 24.0f, result);
    EXPECT_TRUE(result.metrics.isRightToLeft);
    ASSERT_GT(result.glyphs.size(), 0u);
    ASSERT_GT(result.metrics.width, 0.0f);

    float minX = 1e30f;
    float maxRight = -1e30f;
    for (const auto& gp : result.glyphs)
    {
        minX = std::min(minX, gp.x);
        maxRight = std::max(maxRight, gp.x + gp.width);
        EXPECT_GE(gp.x, -1.0f) << "RTL glyphs must sit in [0, width], not shifted negative";
        EXPECT_LE(gp.x + gp.width, result.metrics.width + 1.0f);
    }
    EXPECT_LT(minX, result.metrics.width * 0.25f);
    EXPECT_GT(maxRight, result.metrics.width * 0.75f);

    // MeasureUtf8, MeasureText caret map, and ShapeText must agree on direction and width.
    const auto measured = fa.MeasureText(arabic, 24.0f);
    EXPECT_TRUE(measured.metrics.isRightToLeft);
    EXPECT_NEAR(measured.metrics.width, result.metrics.width, 0.1f);
    ASSERT_FALSE(measured.caretXByByte.empty());
    EXPECT_FLOAT_EQ(measured.caretXByByte.front(), 0.0f);
    EXPECT_NEAR(measured.caretXByByte.back(), result.metrics.width, 0.1f);
    for (size_t i = 1; i < measured.caretXByByte.size(); ++i)
        EXPECT_GE(measured.caretXByByte[i], measured.caretXByByte[i - 1] - 1e-4f);
}

TEST(FontAtlasShapingTests, MixedArabicAndLatinSplitsBidiRunsInVisualOrder)
{
    // 1) RTL Arabic paragraph with embedded LTR digits using NotoSansArabic-Regular.ttf:
    //    "مرحبا 18" puts "18" on the visual left in LTR order ('1' left of '8') and Arabic on the right.
    {
        FontAtlas fa;
        auto font = (GameEngine::Platform::GetExecutablePath().parent_path() /
                     "TestData/Text/NotoSansArabic-Regular.ttf").string();
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFontBytes(font, bytes));
        ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

        FontAtlas::ShapeResult refDigits;
        fa.ShapeText("18", 24.0f, refDigits);
        ASSERT_EQ(refDigits.glyphs.size(), 2u);
        ASSERT_GT(refDigits.glyphs[1].width, refDigits.glyphs[0].width + 0.5f)
            << "control: '8' is wider than '1'";

        const char* arabicThenDigits = "\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 18";
        FontAtlas::ShapeResult rtlMixed;
        fa.ShapeText(arabicThenDigits, 24.0f, rtlMixed);
        EXPECT_TRUE(rtlMixed.metrics.isRightToLeft);
        ASSERT_GT(rtlMixed.glyphs.size(), 2u);
        EXPECT_NEAR(rtlMixed.glyphs[0].width, refDigits.glyphs[0].width, 0.5f)
            << "embedded LTR '1' must precede '8' on the visual left of an RTL paragraph";
        EXPECT_NEAR(rtlMixed.glyphs[1].width, refDigits.glyphs[1].width, 0.5f);
        EXPECT_LT(rtlMixed.glyphs[0].x, rtlMixed.glyphs[1].x);
        for (const auto& gp : rtlMixed.glyphs)
        {
            EXPECT_GE(gp.x, -1.0f);
            EXPECT_LE(gp.x + gp.width, rtlMixed.metrics.width + 1.0f);
        }

        const auto measured = fa.MeasureText(arabicThenDigits, 24.0f);
        EXPECT_TRUE(measured.metrics.isRightToLeft);
        EXPECT_NEAR(measured.metrics.width, rtlMixed.metrics.width, 0.1f);
        EXPECT_NEAR(measured.caretXByByte.back(), rtlMixed.metrics.width, 0.1f);
    }

    // 2) RTL Hebrew paragraph with embedded Latin ("אב-Ai") and LTR Latin+Hebrew ("Ai-אב")
    //    using Roboto-Regular.ttf: embedded "Ai" stays LTR ('A' left of 'i') in both directions.
    {
        FontAtlas fa;
        auto font = FindFallbackFont();
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFontBytes(font, bytes));
        ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

        FontAtlas::ShapeResult refAi;
        fa.ShapeText("Ai", 24.0f, refAi);
        ASSERT_EQ(refAi.glyphs.size(), 2u);
        ASSERT_GT(refAi.glyphs[0].width, refAi.glyphs[1].width + 1.0f) << "control: 'A' is wider than 'i'";

        const char* hebrewThenLatin = "\xD7\x90\xD7\x91-Ai";
        FontAtlas::ShapeResult rtlMixed;
        fa.ShapeText(hebrewThenLatin, 24.0f, rtlMixed);
        EXPECT_TRUE(rtlMixed.metrics.isRightToLeft);
        ASSERT_EQ(rtlMixed.glyphs.size(), 5u); // 'A', 'i', '-', then a box for bet and for alef
        EXPECT_NEAR(rtlMixed.glyphs[0].width, refAi.glyphs[0].width, 0.5f)
            << "embedded LTR 'A' must stay left of 'i' in RTL paragraph";
        EXPECT_NEAR(rtlMixed.glyphs[1].width, refAi.glyphs[1].width, 0.5f);
        EXPECT_LT(rtlMixed.glyphs[0].x, rtlMixed.glyphs[1].x);
        EXPECT_LT(rtlMixed.glyphs[1].x, rtlMixed.glyphs[2].x);
        for (const auto& gp : rtlMixed.glyphs)
        {
            EXPECT_GE(gp.x, -1.0f);
            EXPECT_LE(gp.x + gp.width, rtlMixed.metrics.width + 1.0f);
        }

        const char* latinThenHebrew = "Ai-\xD7\x90\xD7\x91";
        FontAtlas::ShapeResult ltrMixed;
        fa.ShapeText(latinThenHebrew, 24.0f, ltrMixed);
        EXPECT_FALSE(ltrMixed.metrics.isRightToLeft);
        ASSERT_EQ(ltrMixed.glyphs.size(), 5u); // 'A', 'i', '-', then a box for bet and for alef
        EXPECT_NEAR(ltrMixed.glyphs[0].width, refAi.glyphs[0].width, 0.5f);
        EXPECT_NEAR(ltrMixed.glyphs[1].width, refAi.glyphs[1].width, 0.5f);
        EXPECT_LT(ltrMixed.glyphs[0].x, ltrMixed.glyphs[1].x);
        EXPECT_LT(ltrMixed.glyphs[1].x, ltrMixed.glyphs[2].x);
    }
}

TEST(FontAtlasShapingTests, CommonPlusInheritedStaysInOneShapedRun)
{
    FontAtlas fa;
    auto font = FindFallbackFont();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    // Digit '1' (HB_SCRIPT_COMMON) + combining acute U+0301 (HB_SCRIPT_INHERITED),
    // and heart U+2764 (COMMON) + VS16 U+FE0F (INHERITED): each pair has no concrete
    // script and must stay in one HarfBuzz run (1 typographic cluster, not split into 2).
    const float kTrackPx = 10.0f;
    for (const char* seq : {"1\xCC\x81", "\xE2\x9D\xA4\xEF\xB8\x8F"})
    {
        SCOPED_TRACE(seq);
        const auto untracked = fa.MeasureUtf8(seq, 24.0f, 0.0f);
        const auto tracked = fa.MeasureUtf8(seq, 24.0f, kTrackPx);
        EXPECT_NEAR(tracked.width - untracked.width, kTrackPx, 0.25f)
            << "COMMON + INHERITED sequence must stay in one HarfBuzz cluster";

        FontAtlas::ShapeResult shapedTracked;
        fa.ShapeText(seq, 24.0f, shapedTracked, 0xFF000000u, kTrackPx);
        EXPECT_NEAR(shapedTracked.metrics.width, tracked.width, 0.25f);
    }
}

TEST(FontAtlasShapingTests, StrayPdiAndUnassignedAndExplicitControlsFollowUax9)
{
    // 1) Stray leading unmatched PDI (U+2069) before Arabic must be ignored by P2-P3.
    {
        FontAtlas fa;
        auto font = (GameEngine::Platform::GetExecutablePath().parent_path() /
                     "TestData/Text/NotoSansArabic-Regular.ttf").string();
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFontBytes(font, bytes));
        ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

        const char* strayPdiArabic = "\xE2\x81\xA9\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7";
        const auto measured = fa.MeasureUtf8(strayPdiArabic, 24.0f);
        FontAtlas::ShapeResult shaped;
        fa.ShapeText(strayPdiArabic, 24.0f, shaped);
        EXPECT_TRUE(measured.isRightToLeft);
        EXPECT_TRUE(shaped.metrics.isRightToLeft);

        // 2) Unassigned codepoint (U+0378, utf8proc bidi_class == 0) defaults to strong L.
        const char* unassignedThenArabic = "\xCD\xB8\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7";
        const auto unassignedMeasured = fa.MeasureUtf8(unassignedThenArabic, 24.0f);
        FontAtlas::ShapeResult unassignedShaped;
        fa.ShapeText(unassignedThenArabic, 24.0f, unassignedShaped);
        EXPECT_FALSE(unassignedMeasured.isRightToLeft);
        EXPECT_FALSE(unassignedShaped.metrics.isRightToLeft);
    }

    // 3) Unclosed RLO (U+202E) before '\n' resets on paragraph separator B (UAX #9 X8),
    //    so "Ai" on paragraph 2 keeps LTR order ('A' left of 'i').
    {
        FontAtlas fa;
        auto font = FindFallbackFont();
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFontBytes(font, bytes));
        ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

        FontAtlas::ShapeResult refAi;
        fa.ShapeText("Ai", 24.0f, refAi);
        ASSERT_EQ(refAi.glyphs.size(), 2u);
        ASSERT_GT(refAi.glyphs[0].width, refAi.glyphs[1].width + 1.0f);

        const char* rloAcrossPara = "\xE2\x80\xAE" "ab\nAi";
        FontAtlas::ShapeResult shaped;
        fa.ShapeText(rloAcrossPara, 24.0f, shaped);
        ASSERT_GE(shaped.glyphs.size(), 4u);
        const size_t n = shaped.glyphs.size();
        EXPECT_NEAR(shaped.glyphs[n - 2].width, refAi.glyphs[0].width, 0.5f)
            << "unclosed RLO must not leak past paragraph separator into 'Ai'";
        EXPECT_NEAR(shaped.glyphs[n - 1].width, refAi.glyphs[1].width, 0.5f);
        EXPECT_LT(shaped.glyphs[n - 2].x, shaped.glyphs[n - 1].x);

        // 4) Overflowing repeated FSI (U+2068) stays bounded and completes cleanly.
        std::string manyFsi;
        manyFsi.reserve(2000 * 3 + 1);
        for (int i = 0; i < 2000; ++i)
            manyFsi += "\xE2\x81\xA8";
        manyFsi += 'A';
        FontAtlas::ShapeResult fsiShaped;
        fa.ShapeText(manyFsi, 24.0f, fsiShaped);
        EXPECT_FALSE(fsiShaped.metrics.isRightToLeft);
        EXPECT_GT(fsiShaped.glyphs.size(), 0u);

        // 5) Unclosed FSI before '\n' must stop at paragraph separator B (UAX #9 X5c),
        //    so "123!" stays in LTR order instead of flipping to "!123" from paragraph 2's Arabic.
        FontAtlas::ShapeResult ref123Bang;
        fa.ShapeText("123!", 24.0f, ref123Bang);
        ASSERT_EQ(ref123Bang.glyphs.size(), 4u);
        ASSERT_GT(ref123Bang.glyphs[0].width, ref123Bang.glyphs[3].width + 1.0f);

        const char* fsiAcrossPara = "a\xE2\x81\xA8" "123!\n\xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7";
        FontAtlas::ShapeResult fsiParaShaped;
        fa.ShapeText(fsiAcrossPara, 24.0f, fsiParaShaped);
        ASSERT_GE(fsiParaShaped.glyphs.size(), 5u);
        EXPECT_FALSE(fsiParaShaped.metrics.isRightToLeft);
        for (size_t i = 0; i < 4; ++i)
            EXPECT_NEAR(fsiParaShaped.glyphs[1 + i].width, ref123Bang.glyphs[i].width, 0.5f)
                << "unclosed FSI must not scan across '\\n' into paragraph 2 (glyph " << i << ")";
        EXPECT_LT(fsiParaShaped.glyphs[1].x, fsiParaShaped.glyphs[4].x);

        // 6) Repeated FSI + '\n' pairs stop in O(1) at B instead of scanning quadratically.
        std::string repeatedFsiNl;
        repeatedFsiNl.reserve(1000 * 4 + 1);
        for (int i = 0; i < 1000; ++i)
            repeatedFsiNl += "\xE2\x81\xA8\n";
        repeatedFsiNl += 'A';
        FontAtlas::ShapeResult fsiNlShaped;
        fa.ShapeText(repeatedFsiNl, 24.0f, fsiNlShaped);
        EXPECT_FALSE(fsiNlShaped.metrics.isRightToLeft);
        EXPECT_GT(fsiNlShaped.glyphs.size(), 0u);
    }
}

TEST(FontAtlasShapingTests, MultilineTailReflowPreservesParagraphDirectionAndPostNewlineIsolates)
{
    using GameEngine::Rendering::Text::StyledRun;
    using GameEngine::Rendering::Text::TextLayout;

    FontAtlas fa;
    auto font = (GameEngine::Platform::GetExecutablePath().parent_path() /
                 "TestData/Text/NotoSansArabic-Regular.ttf").string();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    FontAtlas::ShapeResult refDigits;
    fa.ShapeText("18", 24.0f, refDigits);
    ASSERT_EQ(refDigits.glyphs.size(), 2u);
    ASSERT_GT(refDigits.glyphs[1].width, refDigits.glyphs[0].width + 0.5f);

    // Paragraph 1 is LTR ("abc"), paragraph 2 is RTL ("18 مرحبا"): under RTL base
    // direction "18" sits on the visual RIGHT (last 2 glyphs); under LTR base direction
    // "18" would sit on the visual LEFT (first 2 glyphs).
    const std::string doc = "abc\n18 \xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7";
    const size_t para2Start = doc.find('\n') + 1;

    StyledRun run{};
    run.Font = &fa;
    run.Text = doc;
    run.PixelSize = 24.0f;

    const auto full = TextLayout::ShapeMultiline(std::span<const StyledRun>(&run, 1), 400.0f);
    const auto tail = TextLayout::ShapeMultiline(std::span<const StyledRun>(&run, 1), 400.0f, 0.0f,
                                                 TextLayout::WordBreak::Normal, para2Start);
    ASSERT_EQ(full.LineBreaks.size(), 2u);
    ASSERT_EQ(tail.LineBreaks.size(), 1u);

    const auto& fullLine2 = full.LineBreaks[1];
    const auto& tailLine = tail.LineBreaks[0];
    const size_t fullCount = fullLine2.GlyphEnd - fullLine2.GlyphStart;
    const size_t tailCount = tailLine.GlyphEnd - tailLine.GlyphStart;
    ASSERT_EQ(tailCount, fullCount);
    ASSERT_GT(tailCount, 2u);
    for (size_t i = 0; i < tailCount; ++i)
    {
        EXPECT_NEAR(tail.Glyphs[tailLine.GlyphStart + i].x, full.Glyphs[fullLine2.GlyphStart + i].x, 0.1f);
        EXPECT_NEAR(tail.Glyphs[tailLine.GlyphStart + i].width, full.Glyphs[fullLine2.GlyphStart + i].width, 0.1f);
    }
    // Under RTL base direction, "18" sits on the visual right (last two glyphs, '1' left of '8').
    EXPECT_NEAR(tail.Glyphs[tailLine.GlyphEnd - 2].width, refDigits.glyphs[0].width, 0.5f);
    EXPECT_NEAR(tail.Glyphs[tailLine.GlyphEnd - 1].width, refDigits.glyphs[1].width, 0.5f);
    EXPECT_LT(tail.Glyphs[tailLine.GlyphEnd - 2].x, tail.Glyphs[tailLine.GlyphEnd - 1].x);

    // Post-'\n' paragraph starting with an LRI..PDI isolate containing strong LTR 'A'
    // followed by "18 مرحبا": isolate skipping must carry across single-codepoint atoms
    // so paragraph 2 still resolves RTL (placing "18" on the visual right, not the left).
    const std::string isoDoc = "abc\n\xE2\x81\xA6" "A" "\xE2\x81\xA9" "18 \xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7";
    const size_t isoPara2Start = isoDoc.find('\n') + 1;
    run.Text = isoDoc;

    const auto isoFull = TextLayout::ShapeMultiline(std::span<const StyledRun>(&run, 1), 400.0f);
    const auto isoTail = TextLayout::ShapeMultiline(std::span<const StyledRun>(&run, 1), 400.0f, 0.0f,
                                                    TextLayout::WordBreak::Normal, isoPara2Start);
    ASSERT_EQ(isoFull.LineBreaks.size(), 2u);
    ASSERT_EQ(isoTail.LineBreaks.size(), 1u);

    const auto& isoLine2 = isoFull.LineBreaks[1];
    const auto& isoTailLine = isoTail.LineBreaks[0];
    const size_t isoCount = isoLine2.GlyphEnd - isoLine2.GlyphStart;
    ASSERT_EQ(isoTailLine.GlyphEnd - isoTailLine.GlyphStart, isoCount);
    ASSERT_GT(isoCount, 2u);
    for (size_t i = 0; i < isoCount; ++i)
    {
        EXPECT_NEAR(isoTail.Glyphs[isoTailLine.GlyphStart + i].x, isoFull.Glyphs[isoLine2.GlyphStart + i].x, 0.1f);
        EXPECT_NEAR(isoTail.Glyphs[isoTailLine.GlyphStart + i].width, isoFull.Glyphs[isoLine2.GlyphStart + i].width, 0.1f);
    }
    // The isolate comes first in logical order, so it is the right-most glyph: the Arabic
    // test font has no 'A', which draws the missing-glyph box. "18" stands just left of it.
    EXPECT_NEAR(isoFull.Glyphs[isoLine2.GlyphEnd - 3].width, refDigits.glyphs[0].width, 0.5f);
    EXPECT_NEAR(isoFull.Glyphs[isoLine2.GlyphEnd - 2].width, refDigits.glyphs[1].width, 0.5f);
    EXPECT_LT(isoFull.Glyphs[isoLine2.GlyphEnd - 3].x, isoFull.Glyphs[isoLine2.GlyphEnd - 2].x);
    EXPECT_LT(isoFull.Glyphs[isoLine2.GlyphEnd - 2].x, isoFull.Glyphs[isoLine2.GlyphEnd - 1].x);
}

namespace
{

// Returns the visual sequence of run slices (stripping BiDi isolate/embedding controls)
// so tests can inspect exact UAX #9 visual ordering independent of font glyph coverage.
std::string VisualRunsText(std::string_view utf8, const GameEngine::Rendering::Text::Detail::BidiRunLayout& layout)
{
    std::string out;
    for (const size_t idx : layout.VisualOrder)
    {
        const auto& run = layout.LogicalRuns[idx];
        std::string_view slice = utf8.substr(run.ByteStart, run.ByteEnd - run.ByteStart);
        // If an RTL run has multiple codepoints, reverse codepoint order to reflect visual order.
        std::vector<std::string_view> cps;
        size_t pos = 0;
        while (pos < slice.size())
        {
            const unsigned char c = static_cast<unsigned char>(slice[pos]);
            size_t len = 1;
            if ((c >> 5) == 0x6 && pos + 1 < slice.size())
                len = 2;
            else if ((c >> 4) == 0xE && pos + 2 < slice.size())
                len = 3;
            else if ((c >> 3) == 0x1E && pos + 3 < slice.size())
                len = 4;
            const std::string_view cp = slice.substr(pos, len);
            // Skip explicit BiDi controls U+202A..U+202E and U+2066..U+2069.
            const bool isExplicitCtrl =
                (len == 3 && static_cast<unsigned char>(cp[0]) == 0xE2 &&
                 ((static_cast<unsigned char>(cp[1]) == 0x80 &&
                   static_cast<unsigned char>(cp[2]) >= 0xAA && static_cast<unsigned char>(cp[2]) <= 0xAE) ||
                  (static_cast<unsigned char>(cp[1]) == 0x81 &&
                   static_cast<unsigned char>(cp[2]) >= 0xA6 && static_cast<unsigned char>(cp[2]) <= 0xA9)));
            if (!isExplicitCtrl)
                cps.push_back(cp);
            pos += len;
        }
        if ((run.Level & 1u) != 0)
            std::reverse(cps.begin(), cps.end());
        for (std::string_view cp : cps)
            out.append(cp);
    }
    return out;
}

uint8_t LevelAtByte(const GameEngine::Rendering::Text::Detail::BidiRunLayout& layout, size_t byteOffset)
{
    for (const auto& run : layout.LogicalRuns)
    {
        if (byteOffset >= run.ByteStart && byteOffset < run.ByteEnd)
            return run.Level;
    }
    return 255u;
}

} // namespace

TEST(FontAtlasShapingTests, IsolatingRunSequencesAndEmptyEmbeddingsFollowUax9X10)
{
    namespace Detail = GameEngine::Rendering::Text::Detail;

    // 1) UAX #9 X10 isolating run sequence: "a" + RLI + "א" + PDI + "!ב".
    //    Linking "a + RLI" with "PDI + ! + ב" at level 0 gives "!" level 0 (N2),
    //    producing visual order "aא!ב" instead of "aב!א".
    {
        const std::string text = "a\xE2\x81\xA7\xD7\x90\xE2\x81\xA9!\xD7\x91";
        Detail::BidiRunLayout layout;
        Detail::ResolveBidiRunsUtf8(text, layout);
        EXPECT_FALSE(layout.IsRightToLeft);

        const size_t bangByte = text.find('!');
        ASSERT_NE(bangByte, std::string::npos);
        EXPECT_EQ(LevelAtByte(layout, bangByte), 0u)
            << "'!' after PDI must resolve to outer level 0 via X10 isolating run sequence";
        EXPECT_EQ(VisualRunsText(text, layout), "a\xD7\x90!\xD7\x91");
    }

    // 2) End-to-end FontAtlas::ShapeText with NotoSansArabic:
    //    "a" + RLI + "ا" (narrow alef) + PDI + "!ب" (wide beh) puts narrow alef left of '!' and wide beh right.
    {
        FontAtlas fa;
        auto font = (GameEngine::Platform::GetExecutablePath().parent_path() /
                     "TestData/Text/NotoSansArabic-Regular.ttf").string();
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFontBytes(font, bytes));
        ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

        FontAtlas::ShapeResult refAlef;
        FontAtlas::ShapeResult refBeh;
        fa.ShapeText("\xD8\xA7", 24.0f, refAlef);
        fa.ShapeText("\xD8\xA8", 24.0f, refBeh);
        ASSERT_EQ(refAlef.glyphs.size(), 1u);
        ASSERT_EQ(refBeh.glyphs.size(), 1u);
        ASSERT_GT(refBeh.glyphs[0].width, refAlef.glyphs[0].width + 3.0f)
            << "control: Arabic beh must be visibly wider than alef";

        const std::string arabicIso = "a\xE2\x81\xA7\xD8\xA7\xE2\x81\xA9!\xD8\xA8";
        FontAtlas::ShapeResult shaped;
        fa.ShapeText(arabicIso, 24.0f, shaped);
        EXPECT_FALSE(shaped.metrics.isRightToLeft);
        ASSERT_GE(shaped.glyphs.size(), 3u);
        const size_t n = shaped.glyphs.size();
        // Last three visible glyphs are alef, '!', beh (not beh, '!', alef).
        EXPECT_NEAR(shaped.glyphs[n - 3].width, refAlef.glyphs[0].width, 0.5f)
            << "isolated alef must draw left of '!'";
        EXPECT_NEAR(shaped.glyphs[n - 1].width, refBeh.glyphs[0].width, 0.5f)
            << "trailing beh must draw right of '!'";
        EXPECT_LT(shaped.glyphs[n - 3].x, shaped.glyphs[n - 2].x);
        EXPECT_LT(shaped.glyphs[n - 2].x, shaped.glyphs[n - 1].x);
    }

    // 3) Nested isolates: "a" + RLI + "א" + LRI + "b" + PDI + "ג" + PDI + "!ב"
    //    Inner RTL sequence ("א" + LRI + PDI + "ג") reverses around "b" -> "גbא",
    //    while outer sequence still gives "!" level 0 -> visual order "aגbא!ב".
    {
        const std::string nested =
            "a\xE2\x81\xA7\xD7\x90\xE2\x81\xA6" "b\xE2\x81\xA9\xD7\x92\xE2\x81\xA9!\xD7\x91";
        Detail::BidiRunLayout layout;
        Detail::ResolveBidiRunsUtf8(nested, layout);
        EXPECT_FALSE(layout.IsRightToLeft);
        const size_t bangByte = nested.find('!');
        ASSERT_NE(bangByte, std::string::npos);
        EXPECT_EQ(LevelAtByte(layout, bangByte), 0u);
        EXPECT_EQ(VisualRunsText(nested, layout), "a\xD7\x92" "b\xD7\x90!\xD7\x91");
    }

    // 4) Empty RLE...PDF and LRE...PDF must not split enclosing level runs (UAX #9 §5.2):
    //    - "a" + RLE + PDF + "!b" keeps one contiguous level-0 run.
    //    - "ا" + LRE + PDF + "1+2" keeps AL context into "1+2" so W2 turns 1,2 into AN -> visual "2+1ا".
    {
        const std::string emptyRle = "a\xE2\x80\xAB\xE2\x80\xAC!b";
        Detail::BidiRunLayout layout;
        Detail::ResolveBidiRunsUtf8(emptyRle, layout);
        EXPECT_EQ(layout.LogicalRuns.size(), 1u)
            << "empty RLE...PDF must not split a single level-0 run";
        EXPECT_EQ(layout.LogicalRuns[0].Level, 0u);

        const std::string emptyLreW2 = "\xD8\xA7\xE2\x80\xAA\xE2\x80\xAC" "1+2";
        Detail::BidiRunLayout w2Layout;
        Detail::ResolveBidiRunsUtf8(emptyLreW2, w2Layout);
        EXPECT_TRUE(w2Layout.IsRightToLeft);
        EXPECT_EQ(VisualRunsText(emptyLreW2, w2Layout), "2+1\xD8\xA7")
            << "empty LRE...PDF must not block AL -> W2 EN-to-AN conversion";
    }
}

TEST(FontAtlasShapingTests, ManyAlternatingBidiRunsAvoidQuadraticAllocations)
{
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;

    FontAtlas fa;
    auto font = FindFallbackFont();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    // Warm atlas Slug data for both glyphs on the main thread so the worker thread
    // measures only shaping/BiDi scratch growth, not one-time glyph curve packing.
    FontAtlas::ShapeResult warm;
    fa.ShapeText("a\xD7\x90", 24.0f, warm);

    std::string alternating;
    alternating.reserve(2000 * 3);
    for (int i = 0; i < 2000; ++i)
        alternating += "a\xD7\x90";

    std::uint64_t coldThreadAllocs = 0;
    size_t shapedGlyphCount = 0;
    std::thread worker([&]() {
        FontAtlas::ShapeResult result;
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        fa.ShapeText(alternating, 24.0f, result);
        coldThreadAllocs = scope.Count();
        shapedGlyphCount = result.glyphs.size();
    });
    worker.join();

    EXPECT_EQ(shapedGlyphCount, 4000u); // 'a' and the missing-glyph box for each alef
    EXPECT_LE(coldThreadAllocs, 64u)
        << "shaping 2,000 alternating BiDi runs on a cold thread made " << coldThreadAllocs
        << " heap allocations (quadratic out.Reserve regression)";
}

TEST(FontAtlasShapingTests, LtrStringsMatchMainBaselineGlyphIndicesAndPositions)
{
#if !defined(GE_HAVE_HARFBUZZ)
    GTEST_SKIP() << "HarfBuzz not available";
#else
    using GameEngine::Rendering::Text::ShapingOutput;
    using GameEngine::Rendering::Text::StyledRun;
    using GameEngine::Rendering::Text::TextLayout;
    namespace Detail = GameEngine::Rendering::Text::Detail;

    FontAtlas fa;
    auto font = FindFallbackFont();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    // Stored golden outputs captured from pre-BiDi main (b46ff3befc) on staged
    // Roboto-Regular.ttf (atlas 48px, render 24px, unhinted HarfBuzz/FreeType).
    // "office waffle" exercises Roboto's actual GSUB fi (1834) and fl (1835) ligatures.
    struct GoldenLtrCase
    {
        const char* Text;
        std::vector<uint32_t> GlyphIds;
        std::vector<float> VisibleGlyphX;
        float TotalWidth;
    };

    const GoldenLtrCase kGoldenCases[] = {
        {
            "Hello, World! 123",
            {45, 74, 81, 81, 84, 17, 5, 60, 84, 87, 81, 73, 6, 5, 22, 23, 24},
            {1.980469f, 18.199219f, 31.656250f, 37.484375f, 42.550781f, 55.511719f,
             66.542969f, 87.832031f, 102.093750f, 110.406250f, 115.519531f, 129.820312f,
             142.062500f, 154.636719f, 168.125000f},
            180.500000f,
        },
        {
            "Caf\xC3\xA9 na\xC3\xAFve r\xC3\xA9sum\xC3\xA9",
            {40, 70, 75, 2317, 5, 83, 70, 2323, 91, 74, 5, 87, 2317, 88, 90, 82, 2317},
            {1.394531f, 16.902344f, 29.382812f, 38.105469f, 57.320312f, 70.199219f,
             81.167969f, 88.292969f, 100.621094f, 119.835938f, 127.410156f, 140.152344f,
             153.007812f, 166.277344f, 186.777344f},
            198.406250f,
        },
        {
            "2026-12-14 (3.14)",
            {23, 21, 23, 27, 18, 22, 23, 18, 22, 25, 5, 13, 24, 19, 22, 25, 14},
            {1.089844f, 14.824219f, 28.042969f, 41.976562f, 54.339844f, 62.523438f,
             75.097656f, 87.917969f, 96.101562f, 108.207031f, 128.566406f, 136.312500f,
             150.375000f, 157.000000f, 169.105469f, 182.406250f},
            190.304688f,
        },
        {
            "office waffle",
            {84, 75, 1834, 72, 74, 5, 92, 70, 75, 1835, 74},
            {1.066406f, 14.390625f, 22.386719f, 36.390625f, 48.964844f, 67.042969f,
             85.855469f, 98.335938f, 106.671875f, 120.691406f},
            132.320312f,
        },
    };

    constexpr float kPosTolPx = 1e-3f;
    for (const GoldenLtrCase& c : kGoldenCases)
    {
        SCOPED_TRACE(c.Text);

        ShapingOutput raw;
        Detail::FontAtlasTestAccess::ShapeGlyphs(fa, c.Text, 24.0f, raw);
        EXPECT_FALSE(raw.isRTL);
        EXPECT_EQ(raw.glyphIds, c.GlyphIds);

        FontAtlas::ShapeResult shaped;
        fa.ShapeText(c.Text, 24.0f, shaped);
        EXPECT_FALSE(shaped.metrics.isRightToLeft);
        EXPECT_NEAR(shaped.metrics.width, c.TotalWidth, kPosTolPx);
        ASSERT_EQ(shaped.glyphs.size(), c.VisibleGlyphX.size());
        for (size_t i = 0; i < c.VisibleGlyphX.size(); ++i)
        {
            EXPECT_NEAR(shaped.glyphs[i].x, c.VisibleGlyphX[i], kPosTolPx) << "glyph " << i;
            if (i > 0)
                EXPECT_GT(shaped.glyphs[i].x, shaped.glyphs[i - 1].x);
        }

        const auto measured = fa.MeasureText(c.Text, 24.0f);
        EXPECT_FALSE(measured.metrics.isRightToLeft);
        EXPECT_NEAR(measured.metrics.width, c.TotalWidth, kPosTolPx);
        ASSERT_FALSE(measured.caretXByByte.empty());
        EXPECT_FLOAT_EQ(measured.caretXByByte.front(), 0.0f);
        EXPECT_NEAR(measured.caretXByByte.back(), c.TotalWidth, kPosTolPx);

        StyledRun run{};
        run.Font = &fa;
        run.Text = c.Text;
        run.PixelSize = 24.0f;
        const auto multi = TextLayout::ShapeMultiline(std::span<const StyledRun>(&run, 1), 0.0f);
        EXPECT_FALSE(multi.Metrics.isRightToLeft);
        EXPECT_NEAR(multi.Metrics.width, c.TotalWidth, kPosTolPx);
        ASSERT_EQ(multi.Glyphs.size(), c.VisibleGlyphX.size());
        for (size_t i = 0; i < c.VisibleGlyphX.size(); ++i)
            EXPECT_NEAR(multi.Glyphs[i].x, c.VisibleGlyphX[i], kPosTolPx) << "multiline glyph " << i;
    }
#endif
}

TEST(FontAtlasShapingTests, ArabicLetterConvertsEuropeanNumbersViaUax9W2)
{
    namespace Detail = GameEngine::Rendering::Text::Detail;

    // UAX #9 W2: AL ("ا") converts following EN ("1", "2") to AN; W4 does not bind ES ("+")
    // between ANs, so "+" falls back to R at level 1 while "1" and "2" sit at level 2 -> visual "2+1ا".
    {
        const std::string text = "\xD8\xA7" "1+2";
        Detail::BidiRunLayout layout;
        Detail::ResolveBidiRunsUtf8(text, layout);
        EXPECT_TRUE(layout.IsRightToLeft);
        EXPECT_EQ(VisualRunsText(text, layout), "2+1\xD8\xA7");
        EXPECT_EQ(LevelAtByte(layout, text.find('+')), 1u);
    }

    // End-to-end FontAtlas::ShapeText with '-' (also UAX #9 class ES, present in NotoSansArabic):
    // "ا1-8" shapes visually as "8-1ا" (wide '8' on the visual left, narrow '1' to the right of '-').
    {
        FontAtlas fa;
        auto font = (GameEngine::Platform::GetExecutablePath().parent_path() /
                     "TestData/Text/NotoSansArabic-Regular.ttf").string();
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFontBytes(font, bytes));
        ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

        FontAtlas::ShapeResult ref1;
        FontAtlas::ShapeResult ref8;
        fa.ShapeText("1", 24.0f, ref1);
        fa.ShapeText("8", 24.0f, ref8);
        ASSERT_EQ(ref1.glyphs.size(), 1u);
        ASSERT_EQ(ref8.glyphs.size(), 1u);
        ASSERT_GT(ref8.glyphs[0].width, ref1.glyphs[0].width + 0.5f);

        FontAtlas::ShapeResult shaped;
        fa.ShapeText("\xD8\xA7" "1-8", 24.0f, shaped);
        EXPECT_TRUE(shaped.metrics.isRightToLeft);
        ASSERT_EQ(shaped.glyphs.size(), 4u);
        EXPECT_NEAR(shaped.glyphs[0].width, ref8.glyphs[0].width, 0.5f)
            << "W2 must place '8' before '-' and '1' in visual order";
        EXPECT_NEAR(shaped.glyphs[2].width, ref1.glyphs[0].width, 0.5f);
    }
}

TEST(FontAtlasShapingTests, TrailingWhitespaceInsideEmbeddingResetsToParagraphLevelViaUax9L1)
{
    namespace Detail = GameEngine::Rendering::Text::Detail;

    // UAX #9 L1: "a" + RLE (U+202B) + "ב" + space + PDF (U+202C)
    // Inside RLE, trailing space initially resolves to level 1; L1 resets trailing WS/PDF to
    // paragraph level 0 so the space stays at the visual right end after "ב".
    {
        const std::string text = "a\xE2\x80\xAB\xD7\x91 \xE2\x80\xAC";
        Detail::BidiRunLayout layout;
        Detail::ResolveBidiRunsUtf8(text, layout);
        EXPECT_FALSE(layout.IsRightToLeft);
        const size_t spaceByte = text.find(' ');
        ASSERT_NE(spaceByte, std::string::npos);
        EXPECT_EQ(LevelAtByte(layout, spaceByte), 0u)
            << "trailing space before PDF must reset to paragraph level 0 under L1";
        EXPECT_EQ(VisualRunsText(text, layout), "a\xD7\x91 ");
    }

    // End-to-end FontAtlas::ShapeText with Arabic beh: when L1 resets the trailing space to level 0,
    // the space draws after beh (right end), so beh stays at the exact same x as without the space.
    // Deleting L1 would keep the space inside the RTL run and shift beh right by the space advance.
    {
        FontAtlas fa;
        auto font = (GameEngine::Platform::GetExecutablePath().parent_path() /
                     "TestData/Text/NotoSansArabic-Regular.ttf").string();
        std::vector<uint8_t> bytes;
        ASSERT_TRUE(LoadFontBytes(font, bytes));
        ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

        FontAtlas::ShapeResult noSpace;
        FontAtlas::ShapeResult withSpace;
        fa.ShapeText("a\xE2\x80\xAB\xD8\xA8\xE2\x80\xAC", 24.0f, noSpace);
        fa.ShapeText("a\xE2\x80\xAB\xD8\xA8 \xE2\x80\xAC", 24.0f, withSpace);
        ASSERT_GE(noSpace.glyphs.size(), 1u);
        ASSERT_EQ(withSpace.glyphs.size(), noSpace.glyphs.size());
        EXPECT_NEAR(withSpace.glyphs.back().x, noSpace.glyphs.back().x, 0.1f)
            << "trailing space must draw at the visual right end, not shift the RTL glyph right";
        EXPECT_GT(withSpace.metrics.width, noSpace.metrics.width + 2.0f);
    }
}

TEST(FontAtlasShapingTests, TailCaretMapMatchesWholeDocumentAcrossParagraphs)
{
    FontAtlas fa;
    auto font = (GameEngine::Platform::GetExecutablePath().parent_path() /
                 "TestData/Text/NotoSansArabic-Regular.ttf").string();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(LoadFontBytes(font, bytes));
    ASSERT_TRUE(fa.LoadFontBytes(bytes.data(), bytes.size(), 48));

    std::string doc;
    for (int i = 0; i < 64; ++i)
        doc += "paragraph line 123\n";
    const size_t tailParaStart = doc.size();
    doc += "18 \xD9\x85\xD8\xB1\xD8\xAD\xD8\xA8\xD8\xA7 24";

    std::vector<float> whole;
    ASSERT_TRUE(fa.BuildCaretMapUtf8(doc, 24.0f, whole));
    ASSERT_EQ(whole.size(), doc.size() + 1);

    for (size_t first = tailParaStart; first < doc.size(); ++first)
    {
        if ((static_cast<unsigned char>(doc[first]) & 0xC0u) == 0x80u)
            continue;
        std::vector<float> tail;
        ASSERT_TRUE(fa.BuildCaretMapUtf8(doc, 24.0f, tail, 0.0f, first));
        ASSERT_EQ(tail.size(), doc.size() - first + 1);
        for (size_t k = 0; k < tail.size(); ++k)
            EXPECT_NEAR(tail[k], whole[first + k] - whole[first], 1e-2f)
                << "first=" << first << " k=" << k;
    }
}

TEST(FontAtlasShapingTests, ArabicIndicDigitsWithNeutralResolveWithoutRtlLetters)
{
    namespace Detail = GameEngine::Rendering::Text::Detail;

    // UAX #9 N1/I1/L2: Arabic-Indic digits (AN) have no R/AL letters, so baseLevel is 0.
    // Neutrals between AN digits resolve to R (level 1) while each AN digit resolves to level 2.
    {
        const std::string text = "\xD9\xA1!\xD9\xA2"; // ١!٢
        Detail::BidiRunLayout layout;
        Detail::ResolveBidiRunsUtf8(text, layout);
        EXPECT_FALSE(layout.IsRightToLeft);
        EXPECT_EQ(LevelAtByte(layout, 0), 2u);
        EXPECT_EQ(LevelAtByte(layout, text.find('!')), 1u);
        EXPECT_EQ(LevelAtByte(layout, text.find('!') + 1), 2u);
        EXPECT_EQ(VisualRunsText(text, layout), "\xD9\xA2!\xD9\xA1"); // ٢!١
    }

    {
        const std::string text = "a \xD9\xA1-\xD9\xA2"; // a ١-٢
        Detail::BidiRunLayout layout;
        Detail::ResolveBidiRunsUtf8(text, layout);
        EXPECT_FALSE(layout.IsRightToLeft);
        EXPECT_EQ(LevelAtByte(layout, 0), 0u);
        EXPECT_EQ(LevelAtByte(layout, text.find('-')), 1u);
        EXPECT_EQ(VisualRunsText(text, layout), "a \xD9\xA2-\xD9\xA1"); // a ٢-١
    }
}

TEST(FontAtlasShapingTests, ParagraphSeparatorParticipatesInRtlVisualReorderingViaUax9L2)
{
    namespace Detail = GameEngine::Rendering::Text::Detail;

    // UAX #9 L1/L2: paragraph separator B ('\n') takes the paragraph embedding level (1 in RTL)
    // and participates in L2 visual reversal, placing '\n' at visual left before the Hebrew text.
    const std::string rtlWithSep = "\xD7\x90\xD7\x91\n";
    Detail::BidiRunLayout rtlLayout;
    Detail::ResolveBidiRunsUtf8(rtlWithSep, rtlLayout);
    EXPECT_TRUE(rtlLayout.IsRightToLeft);
    EXPECT_EQ(LevelAtByte(rtlLayout, rtlWithSep.find('\n')), 1u);
    EXPECT_EQ(VisualRunsText(rtlWithSep, rtlLayout), "\n\xD7\x91\xD7\x90");

    // In an LTR paragraph, '\n' has level 0 and remains at visual right.
    const std::string ltrWithSep = "ab\n";
    Detail::BidiRunLayout ltrLayout;
    Detail::ResolveBidiRunsUtf8(ltrWithSep, ltrLayout);
    EXPECT_FALSE(ltrLayout.IsRightToLeft);
    EXPECT_EQ(LevelAtByte(ltrLayout, ltrWithSep.find('\n')), 0u);
    EXPECT_EQ(VisualRunsText(ltrWithSep, ltrLayout), "ab\n");
}
