// A code point that the face has no glyph for draws the engine's missing-glyph box
// at the face's advance for glyph 0 (or a half-em fallback when glyph 0 has no advance),
// unless it is a code point that draws nothing (Detail::IsInvisibleCodePoint). Measure,
// caret map and drawn pen agree.

#include "FontAtlas_Internal.h"
#include "Platform/Shell.h"
#include "Rendering/Text/FontAtlas.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <ios>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if defined(GE_HAVE_FREETYPE)
#include FT_ADVANCES_H
#endif

using GameEngine::Rendering::Text::FontAtlas;
using GameEngine::Rendering::Text::kHiddenGlyphId;
using GameEngine::Rendering::Text::ShapingOutput;
namespace Detail = GameEngine::Rendering::Text::Detail;

namespace
{

constexpr unsigned kAtlasPx = 48;
constexpr float kRenderPx = 24.0f;
// The space the box leaves free on each side of its advance.
constexpr float kBoxSideInsetEm = 0.075f;
// The text filter's edge goes from 3% to 97% ink over this width in device px
// (SlugEdgeProfileTests.cpp). Two walls further apart than this keep a clear column between them.
constexpr float kTextFilterEdgeRampPx = 1.469f;

// Hebrew alef and bet: no shipped Roboto face has a glyph for either.
constexpr const char* kAlef = "\xD7\x90";
constexpr const char* kGreekThenHebrew = "\xCE\xA9\xCE\xB4-\xD7\x90\xD7\x91"; // Ωδ-אב
constexpr const char* kGreekPrefix = "\xCE\xA9\xCE\xB4-";                    // Ωδ-

std::vector<uint8_t> ReadStagedFont(const char* fileName)
{
    const auto path = GameEngine::Platform::GetExecutablePath().parent_path() / "TestData/Text" / fileName;
    std::ifstream file(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

bool LoadStagedFont(const char* fileName, FontAtlas& atlas)
{
    const std::vector<uint8_t> bytes = ReadStagedFont(fileName);
    return !bytes.empty() && atlas.LoadFontBytes(bytes.data(), bytes.size(), kAtlasPx);
}

uint32_t ReadBigEndian32(const std::vector<uint8_t>& bytes, size_t offset)
{
    return (uint32_t{bytes[offset]} << 24) | (uint32_t{bytes[offset + 1]} << 16) | (uint32_t{bytes[offset + 2]} << 8) |
           uint32_t{bytes[offset + 3]};
}

// Sets the advance of glyph 0 (the first hmtx record) in the bytes of a TrueType face.
// The table directory starts at byte 12, with 16 bytes for each table: tag, checksum, offset, length.
bool SetMissingGlyphAdvance(std::vector<uint8_t>& bytes, uint16_t advance)
{
    constexpr size_t kTableCountOffset = 4;
    constexpr size_t kTableDirectoryOffset = 12;
    constexpr size_t kTableRecordSize = 16;
    if (bytes.size() < kTableDirectoryOffset)
        return false;
    const size_t tableCount = (size_t{bytes[kTableCountOffset]} << 8) | bytes[kTableCountOffset + 1];
    for (size_t i = 0; i < tableCount; ++i)
    {
        const size_t record = kTableDirectoryOffset + i * kTableRecordSize;
        if (record + kTableRecordSize > bytes.size())
            return false;
        if (std::string(reinterpret_cast<const char*>(&bytes[record]), 4) != "hmtx")
            continue;
        const size_t table = ReadBigEndian32(bytes, record + 8);
        if (table + 2 > bytes.size())
            return false;
        bytes[table] = static_cast<uint8_t>(advance >> 8);
        bytes[table + 1] = static_cast<uint8_t>(advance & 0xFF);
        return true;
    }
    return false;
}

// Eight Unicode Default_Ignorable code points that HarfBuzz keeps visible so faces can supply
// regular glyphs for them (hb-unicode.hh, is_default_ignorable).
constexpr std::array<char32_t, 8> kHarfBuzzExemptFillers = {
    0x115F, 0x1160, 0x3164, 0xFFA0, 0x1BCA0, 0x1BCA1, 0x1BCA2, 0x1BCA3,
};

#if defined(GE_HAVE_FREETYPE)
struct CmapEntry
{
    uint32_t CodePoint = 0;
    uint32_t GlyphId = 0;
};

void AppendBigEndian16(std::vector<uint8_t>& out, uint16_t value)
{
    out.push_back(static_cast<uint8_t>(value >> 8));
    out.push_back(static_cast<uint8_t>(value & 0xFF));
}

void AppendBigEndian32(std::vector<uint8_t>& out, uint32_t value)
{
    out.push_back(static_cast<uint8_t>(value >> 24));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(value & 0xFF));
}

void WriteBigEndian32(std::vector<uint8_t>& bytes, size_t offset, uint32_t value)
{
    bytes[offset] = static_cast<uint8_t>(value >> 24);
    bytes[offset + 1] = static_cast<uint8_t>((value >> 16) & 0xFF);
    bytes[offset + 2] = static_cast<uint8_t>((value >> 8) & 0xFF);
    bytes[offset + 3] = static_cast<uint8_t>(value & 0xFF);
}

std::string EncodeCodePointUtf8(char32_t codePoint)
{
    std::string out;
    if (codePoint <= 0x7Fu)
    {
        out.push_back(static_cast<char>(codePoint));
    }
    else if (codePoint <= 0x7FFu)
    {
        out.push_back(static_cast<char>(0xC0u | (codePoint >> 6)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    }
    else if (codePoint <= 0xFFFFu)
    {
        out.push_back(static_cast<char>(0xE0u | (codePoint >> 12)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0u | (codePoint >> 18)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    }
    return out;
}

// Replaces the cmap table of a TrueType face with a single Windows Unicode full-repertoire
// format 12 subtable covering the given strictly ascending (CodePoint, GlyphId) entries.
bool ReplaceCmapWithFormat12(std::vector<uint8_t>& bytes, std::span<const CmapEntry> entries)
{
    constexpr size_t kTableCountOffset = 4;
    constexpr size_t kTableDirectoryOffset = 12;
    constexpr size_t kTableRecordSize = 16;
    if (bytes.size() < kTableDirectoryOffset)
        return false;
    const size_t tableCount = (size_t{bytes[kTableCountOffset]} << 8) | bytes[kTableCountOffset + 1];
    size_t cmapRecord = bytes.size();
    for (size_t i = 0; i < tableCount; ++i)
    {
        const size_t record = kTableDirectoryOffset + i * kTableRecordSize;
        if (record + kTableRecordSize > bytes.size())
            return false;
        if (std::string_view(reinterpret_cast<const char*>(&bytes[record]), 4) == "cmap")
        {
            cmapRecord = record;
            break;
        }
    }
    if (cmapRecord == bytes.size())
        return false;

    while ((bytes.size() & 3u) != 0)
        bytes.push_back(0);
    const uint32_t cmapOffset = static_cast<uint32_t>(bytes.size());

    // cmap header (4 bytes) + one encoding record (8 bytes) for platform 3, encoding 10.
    AppendBigEndian16(bytes, 0);
    AppendBigEndian16(bytes, 1);
    AppendBigEndian16(bytes, 3);
    AppendBigEndian16(bytes, 10);
    AppendBigEndian32(bytes, 12);

    // Format 12 subtable header (16 bytes) + one sequential map group (12 bytes) per entry.
    const uint32_t subtableLength = 16u + static_cast<uint32_t>(entries.size()) * 12u;
    AppendBigEndian16(bytes, 12);
    AppendBigEndian16(bytes, 0);
    AppendBigEndian32(bytes, subtableLength);
    AppendBigEndian32(bytes, 0);
    AppendBigEndian32(bytes, static_cast<uint32_t>(entries.size()));
    for (const CmapEntry& entry : entries)
    {
        AppendBigEndian32(bytes, entry.CodePoint);
        AppendBigEndian32(bytes, entry.CodePoint);
        AppendBigEndian32(bytes, entry.GlyphId);
    }

    const uint32_t cmapLength = static_cast<uint32_t>(bytes.size()) - cmapOffset;
    uint32_t checksum = 0;
    for (size_t offset = cmapOffset; offset < bytes.size(); offset += 4)
        checksum += ReadBigEndian32(bytes, offset);
    WriteBigEndian32(bytes, cmapRecord + 4, checksum);
    WriteBigEndian32(bytes, cmapRecord + 8, cmapOffset);
    WriteBigEndian32(bytes, cmapRecord + 12, cmapLength);
    return true;
}

// The face's own advance for glyph 0, in render pixels at kRenderPx.
float MissingGlyphAdvancePx(FontAtlas& atlas)
{
    FT_Face face = Detail::FontAtlasTestAccess::Face(atlas);
    FT_Fixed advance = 0;
    if (FT_Get_Advance(face, 0, FT_LOAD_NO_SCALE, &advance) != 0)
        return 0.0f;
    return static_cast<float>(advance) * kRenderPx / static_cast<float>(face->units_per_EM);
}
#endif

} // namespace

#if defined(GE_HAVE_FREETYPE)

TEST(FontAtlasMissingGlyphTests, LetterOutsideTheFaceDrawsOneBoxAtTheFaceAdvance)
{
    FontAtlas atlas;
    ASSERT_TRUE(LoadStagedFont("Roboto-Regular.ttf", atlas));
    ASSERT_FALSE(atlas.HasGlyph(0x05D0u)) << "the test needs a letter that Roboto has no glyph for";

    FontAtlas::ShapeResult shaped;
    atlas.ShapeText(kAlef, kRenderPx, shaped);
    ASSERT_EQ(shaped.glyphs.size(), 1u) << "a letter with no glyph must draw the missing-glyph box";

    const FontAtlas::GlyphPlacement& box = shaped.glyphs[0];
    EXPECT_FALSE(box.isColor);
    EXPECT_GT(box.width, 1.0f);
    EXPECT_GT(box.height, 1.0f);

    const float advancePx = MissingGlyphAdvancePx(atlas);
    ASSERT_GT(advancePx, 0.0f);
    EXPECT_NEAR(shaped.metrics.width, advancePx, 0.05f) << "the box takes the face's advance for glyph 0";
    EXPECT_GE(box.x, -0.5f);
    EXPECT_LE(box.x + box.width, shaped.metrics.width + 0.5f) << "the box stays inside its own advance";

    EXPECT_NEAR(atlas.MeasureUtf8(kAlef, kRenderPx).width, shaped.metrics.width, 1e-3f);
    std::vector<float> caret;
    ASSERT_TRUE(atlas.BuildCaretMapUtf8(kAlef, kRenderPx, caret));
    ASSERT_EQ(caret.size(), 3u);
    EXPECT_NEAR(caret[0], 0.0f, 1e-4f);
    EXPECT_NEAR(caret[1], 0.0f, 1e-4f) << "a byte inside the letter maps to its start";
    EXPECT_NEAR(caret[2], shaped.metrics.width, 1e-3f);
}

TEST(FontAtlasMissingGlyphTests, EveryFaceDrawsTheEngineBoxAtItsOwnAdvance)
{
    // Roboto's glyph 0 has its own crossed outline and Roboto Mono's is empty: both draw the engine's box.
    for (const char* fontFile : {"Roboto-Regular.ttf", "RobotoMono-Regular.ttf"})
    {
        SCOPED_TRACE(fontFile);
        FontAtlas atlas;
        ASSERT_TRUE(LoadStagedFont(fontFile, atlas));
        FT_Face face = Detail::FontAtlasTestAccess::Face(atlas);

        FontAtlas::ShapeResult shaped;
        atlas.ShapeText(kAlef, kRenderPx, shaped);
        ASSERT_EQ(shaped.glyphs.size(), 1u);

        const float advancePx = MissingGlyphAdvancePx(atlas);
        const auto* os2 = static_cast<const TT_OS2*>(FT_Get_Sfnt_Table(face, FT_SFNT_OS2));
        ASSERT_NE(os2, nullptr);
        const float capHeightPx = static_cast<float>(os2->sCapHeight) * kRenderPx / static_cast<float>(face->units_per_EM);

        const FontAtlas::GlyphPlacement& box = shaped.glyphs[0];
        const float insetPx = kBoxSideInsetEm * kRenderPx;
        EXPECT_NEAR(shaped.metrics.width, advancePx, 0.05f);
        EXPECT_NEAR(box.x, insetPx, 0.05f) << "0.075 em stays free on the left";
        EXPECT_NEAR(box.width, advancePx - 2.0f * insetPx, 0.05f);
        EXPECT_NEAR(box.height, capHeightPx, 0.05f) << "the box is as tall as a capital letter";
        EXPECT_NEAR(box.y + box.height, shaped.metrics.baseline, 0.05f) << "the box stands on the baseline";
    }
}

TEST(FontAtlasMissingGlyphTests, NeighborBoxesStayApartAndHollowAtSmallAndLargeSizes)
{
    constexpr const char* kThreeLetters = "\xD7\x90\xD7\x91\xD7\x92"; // אבג
    for (const char* fontFile : {"Roboto-Regular.ttf", "RobotoMono-Regular.ttf"})
    {
        FontAtlas atlas;
        ASSERT_TRUE(LoadStagedFont(fontFile, atlas));
        FT_Face face = Detail::FontAtlasTestAccess::Face(atlas);
        Detail::MissingGlyphBoxOutline box;
        ASSERT_TRUE(Detail::BuildMissingGlyphBoxOutline(face, box));
        const float holeEm = static_cast<float>(box.Points[5].x - box.Points[4].x) / static_cast<float>(face->units_per_EM);

        for (const float pixelSize : {11.0f, 24.0f})
        {
            SCOPED_TRACE(std::string(fontFile) + " at " + std::to_string(pixelSize) + " px");
            FontAtlas::ShapeResult shaped;
            atlas.ShapeText(kThreeLetters, pixelSize, shaped);
            ASSERT_EQ(shaped.glyphs.size(), 3u);
            for (size_t i = 0; i + 1 < shaped.glyphs.size(); ++i)
            {
                const float gapPx = shaped.glyphs[i + 1].x - (shaped.glyphs[i].x + shaped.glyphs[i].width);
                EXPECT_GT(gapPx, kTextFilterEdgeRampPx) << "boxes " << i << " and " << i + 1 << " read as one box";
            }
            EXPECT_GT(holeEm * pixelSize, kTextFilterEdgeRampPx) << "the box reads as a filled bar";
        }
    }
}

TEST(FontAtlasMissingGlyphTests, NarrowAdvanceKeepsTheBoxInsideItAndAtLeastHalfAsWide)
{
    // Roboto (2048 units) with a glyph 0 advance of 410 units: the side space is A/4 = 102.5
    // (below 0.075 em = 153.6), so the box goes from 103 to 308, with a stroke of 51.25.
    constexpr uint16_t kNarrowAdvance = 410;
    std::vector<uint8_t> bytes = ReadStagedFont("Roboto-Regular.ttf");
    ASSERT_TRUE(SetMissingGlyphAdvance(bytes, kNarrowAdvance));
    FontAtlas atlas;
    ASSERT_TRUE(atlas.LoadFontBytes(bytes.data(), bytes.size(), kAtlasPx));
    FT_Face face = Detail::FontAtlasTestAccess::Face(atlas);
    ASSERT_EQ(face->units_per_EM, 2048);
    FT_Fixed advance = 0;
    ASSERT_EQ(FT_Get_Advance(face, 0, FT_LOAD_NO_SCALE, &advance), 0);
    ASSERT_EQ(advance, kNarrowAdvance) << "the patched advance did not load";

    Detail::MissingGlyphBoxOutline box;
    ASSERT_TRUE(Detail::BuildMissingGlyphBoxOutline(face, box));
    EXPECT_EQ(box.Points[0].x, 103) << "the side space is a quarter of a narrow advance";
    EXPECT_EQ(box.Points[2].x, 308);
    EXPECT_GT(box.Points[2].x - box.Points[0].x, 0);
    EXPECT_GT(box.Points[4].x, box.Points[0].x) << "the hole is inside the box";
    EXPECT_LT(box.Points[5].x, box.Points[3].x);
    EXPECT_LT(box.Points[4].x, box.Points[5].x) << "the box has a hole";
}

TEST(FontAtlasMissingGlyphTests, BoxIsHollowAndItsStrokeCoversAboutOnePixelAtEditorSizes)
{
    constexpr float kStrokeEm = 0.09f;
    for (const char* fontFile : {"Roboto-Regular.ttf", "RobotoMono-Regular.ttf"})
    {
        FontAtlas atlas;
        ASSERT_TRUE(LoadStagedFont(fontFile, atlas));
        FT_Face face = Detail::FontAtlasTestAccess::Face(atlas);
        Detail::MissingGlyphBoxOutline box;
        ASSERT_TRUE(Detail::BuildMissingGlyphBoxOutline(face, box));
        const float unitsPerEm = static_cast<float>(face->units_per_EM);
        const float boxWidthUnits = static_cast<float>(box.Points[3].x - box.Points[0].x);
        const float boxHeightUnits = static_cast<float>(box.Points[1].y - box.Points[0].y);
        const float strokeUnits = std::min(kStrokeEm * unitsPerEm, 0.25f * std::min(boxWidthUnits, boxHeightUnits));
        EXPECT_NEAR(static_cast<float>(box.Points[4].x - box.Points[0].x), strokeUnits, 1.0f);

        for (const float pixelSize : {11.0f, 12.0f, 13.0f})
        {
            SCOPED_TRACE(std::string(fontFile) + " at " + std::to_string(pixelSize) + " px");
            // Rasterize the outline itself with FreeType's anti-aliasing, two pixels from the edges.
            constexpr long kMarginPx = 2;
            const float scale = pixelSize / unitsPerEm;
            std::array<FT_Vector, 8> points{};
            for (size_t i = 0; i < points.size(); ++i)
                points[i] = {std::lround(box.Points[i].x * scale * 64.0f) + kMarginPx * 64,
                             std::lround(box.Points[i].y * scale * 64.0f) + kMarginPx * 64};
            FT_Outline outline = box.Outline;
            outline.points = points.data();

            const int width = static_cast<int>(std::ceil(box.Points[3].x * scale)) + 2 * kMarginPx;
            const int rows = static_cast<int>(std::ceil(box.Points[1].y * scale)) + 2 * kMarginPx;
            std::vector<unsigned char> pixels(static_cast<size_t>(width * rows), 0);
            FT_Bitmap bitmap{};
            bitmap.width = static_cast<unsigned>(width);
            bitmap.rows = static_cast<unsigned>(rows);
            bitmap.pitch = width;
            bitmap.buffer = pixels.data();
            bitmap.num_grays = 256;
            bitmap.pixel_mode = FT_PIXEL_MODE_GRAY;
            ASSERT_EQ(FT_Outline_Get_Bitmap(face->glyph->library, &outline, &bitmap), 0);

            // The middle row is the same in either row order.
            const int middleRow = rows / 2;
            const float leftPx = box.Points[0].x * scale + kMarginPx;
            const float centerPx = (box.Points[0].x + box.Points[3].x) * 0.5f * scale + kMarginPx;
            const unsigned char* row = pixels.data() + static_cast<size_t>(middleRow * width);
            EXPECT_EQ(row[static_cast<int>(centerPx)], 0) << "the box is hollow: its center has no ink";

            float leftStrokeInk = 0.0f;
            for (int x = 0; x < static_cast<int>(centerPx); ++x)
                leftStrokeInk += row[x] / 255.0f;
            const float strokePx = strokeUnits * scale;
            EXPECT_NEAR(leftStrokeInk, strokePx, 0.15f) << "the left side has the stroke's ink";
            EXPECT_GE(strokePx, 0.8f) << "the stroke covers about one pixel or more";
            const int strokeCenterColumn = static_cast<int>(leftPx + strokePx * 0.5f);
            EXPECT_GT(row[strokeCenterColumn], 96) << "a point on the stroke is inside the ink";
        }
    }
}

TEST(FontAtlasMissingGlyphTests, MixedStringKeepsItsKnownGlyphsInPlace)
{
    FontAtlas atlas;
    ASSERT_TRUE(LoadStagedFont("Roboto-Regular.ttf", atlas));
    const float advancePx = MissingGlyphAdvancePx(atlas);

    FontAtlas::ShapeResult prefix;
    atlas.ShapeText(kGreekPrefix, kRenderPx, prefix);
    ASSERT_EQ(prefix.glyphs.size(), 3u);

    FontAtlas::ShapeResult mixed;
    atlas.ShapeText(kGreekThenHebrew, kRenderPx, mixed);
    ASSERT_EQ(mixed.glyphs.size(), 5u) << "Greek, Greek, hyphen, then one box for each Hebrew letter";
    for (size_t i = 0; i < 3; ++i)
    {
        EXPECT_FLOAT_EQ(mixed.glyphs[i].x, prefix.glyphs[i].x) << "known glyph " << i << " moved";
        EXPECT_FLOAT_EQ(mixed.glyphs[i].width, prefix.glyphs[i].width);
    }
    EXPECT_GE(mixed.glyphs[3].x, prefix.metrics.width - 0.5f) << "the boxes follow the hyphen";
    EXPECT_NEAR(mixed.glyphs[4].x - mixed.glyphs[3].x, advancePx, 0.05f);
    EXPECT_NEAR(mixed.metrics.width, prefix.metrics.width + 2.0f * advancePx, 0.05f);
    EXPECT_NEAR(atlas.MeasureUtf8(kGreekThenHebrew, kRenderPx).width, mixed.metrics.width, 1e-3f);

    // A box between known glyphs moves what follows it by exactly its advance.
    FontAtlas::ShapeResult withoutBox;
    atlas.ShapeText("\xCE\xA9.scene", kRenderPx, withoutBox); // Ω.scene
    FontAtlas::ShapeResult withBox;
    atlas.ShapeText("\xCE\xA9\xD7\x90.scene", kRenderPx, withBox); // Ωא.scene
    ASSERT_EQ(withoutBox.glyphs.size(), 7u);
    ASSERT_EQ(withBox.glyphs.size(), 8u);
    EXPECT_FLOAT_EQ(withBox.glyphs[0].x, withoutBox.glyphs[0].x);
    for (size_t i = 1; i < withoutBox.glyphs.size(); ++i)
        EXPECT_NEAR(withBox.glyphs[i + 1].x, withoutBox.glyphs[i].x + advancePx, 0.05f) << "glyph " << i;
}

TEST(FontAtlasMissingGlyphTests, DefaultIgnorableCodePointsDrawNothingAndTakeNoRoom)
{
    FontAtlas atlas;
    ASSERT_TRUE(LoadStagedFont("Roboto-Regular.ttf", atlas));
    FontAtlas::ShapeResult reference;
    atlas.ShapeText("HH", kRenderPx, reference);
    ASSERT_EQ(reference.glyphs.size(), 2u);

    const char* kIgnorables[] = {
        "\xE2\x80\x8D",             // U+200D zero width joiner
        "\xE2\x80\x8C",             // U+200C zero width non-joiner
        "\xEF\xB8\x8F",             // U+FE0F variation selector 16
        "\xEF\xBB\xBF",             // U+FEFF byte order mark
        "\xC2\xAD",                 // U+00AD soft hyphen
        "\xE2\x80\x8E",             // U+200E left-to-right mark
        "\xE2\x80\x8F",             // U+200F right-to-left mark
        "\xE2\x81\xA6\xE2\x81\xA9", // U+2066 left-to-right isolate, U+2069 pop directional isolate
        "\xE2\x80\xAA\xE2\x80\xAC", // U+202A left-to-right embedding, U+202C pop directional formatting
        "\xE2\x81\xA5",             // U+2065, reserved inside the ignorable range U+2060-206F
        "\xEF\xBF\xB0",             // U+FFF0, reserved and ignorable
        "\xF3\xA0\x80\x80",         // U+E0000, reserved and ignorable
        "\xF3\xA0\xBF\xBF",         // U+E0FFF, reserved and ignorable
    };
    for (const char* ignorable : kIgnorables)
    {
        const std::string text = std::string("H") + ignorable + "H";
        SCOPED_TRACE(text);
        FontAtlas::ShapeResult shaped;
        atlas.ShapeText(text, kRenderPx, shaped);
        ASSERT_EQ(shaped.glyphs.size(), 2u) << "an ignorable code point must draw nothing";
        EXPECT_NEAR(shaped.glyphs[1].x, reference.glyphs[1].x, 1e-3f) << "an ignorable code point takes no room";
        EXPECT_NEAR(shaped.metrics.width, reference.metrics.width, 1e-3f);

        ShapingOutput unshaped;
        Detail::ShapeCodePointsWithoutShaper(Detail::FontAtlasTestAccess::Face(atlas), ignorable, 0.0f, unshaped);
        for (size_t i = 0; i < unshaped.glyphIds.size(); ++i)
        {
            EXPECT_EQ(unshaped.glyphIds[i], kHiddenGlyphId) << "no-shaper glyph " << i;
            EXPECT_EQ(unshaped.xAdv[i], 0.0f) << "no-shaper advance " << i;
        }
    }

    // Each is next to the end of an ignorable range and is not ignorable: it draws a glyph or the box.
    const char* kNextToTheRanges[] = {
        "\xE2\x81\xB0",     // U+2070 superscript zero, after U+2060-206F
        "\xEF\xBF\xAF",     // U+FFEF, reserved, before U+FFF0-FFF8
        "\xEF\xBF\xB9",     // U+FFF9 interlinear annotation anchor, after U+FFF0-FFF8
        "\xF3\xA1\x80\x80", // U+E1000, reserved, after U+E0000-E0FFF
    };
    for (const char* visible : kNextToTheRanges)
    {
        SCOPED_TRACE(visible);
        ShapingOutput unshaped;
        Detail::ShapeCodePointsWithoutShaper(Detail::FontAtlasTestAccess::Face(atlas), visible, 0.0f, unshaped);
        ASSERT_EQ(unshaped.glyphIds.size(), 1u);
        EXPECT_NE(unshaped.glyphIds[0], kHiddenGlyphId) << "a code point outside the ranges must not be hidden";
        EXPECT_GT(unshaped.xAdv[0], 0.0f);
    }
}

TEST(FontAtlasMissingGlyphTests, SeparatorsWithNoGlyphDrawNothingAndOtherControlsDrawABox)
{
    FontAtlas atlas;
    ASSERT_TRUE(LoadStagedFont("Roboto-Regular.ttf", atlas));

    const char* kInvisible[] = {
        "H\nH",             // U+000A line feed
        "H\xE2\x80\xA8H",   // U+2028 line separator
        "H\xE2\x80\xA9H",   // U+2029 paragraph separator
    };
    for (const char* text : kInvisible)
    {
        SCOPED_TRACE(text);
        FontAtlas::ShapeResult shaped;
        atlas.ShapeText(text, kRenderPx, shaped);
        EXPECT_EQ(shaped.glyphs.size(), 2u) << "a separator must not draw a box";
        EXPECT_NEAR(atlas.MeasureUtf8(text, kRenderPx).width, shaped.metrics.width, 1e-3f);
    }

    const char* kVisibleControls[] = {
        "H\x01H", // U+0001 start of heading
        "H\x0CH", // U+000C form feed
    };
    for (const char* text : kVisibleControls)
    {
        SCOPED_TRACE(static_cast<int>(text[1]));
        FontAtlas::ShapeResult shaped;
        atlas.ShapeText(text, kRenderPx, shaped);
        EXPECT_EQ(shaped.glyphs.size(), 3u) << "a control character other than tab, line feed and "
                                               "carriage return draws a visible box";
    }
}

TEST(FontAtlasMissingGlyphTests, NoShaperPathLooksUpOneGlyphForEachCodePoint)
{
    FontAtlas atlas;
    ASSERT_TRUE(LoadStagedFont("Roboto-Regular.ttf", atlas));
    FT_Face face = Detail::FontAtlasTestAccess::Face(atlas);
    ASSERT_EQ(FT_Load_Glyph(face, 0, FT_LOAD_DEFAULT), 0);
    const float missingAdvanceAtlas = face->glyph->advance.x / 64.0f;
    ASSERT_GT(missingAdvanceAtlas, 0.0f);

    ShapingOutput out;
    Detail::ShapeCodePointsWithoutShaper(face, kGreekThenHebrew, 0.0f, out);
    ASSERT_EQ(out.glyphIds.size(), 5u) << "one glyph for each code point, not for each byte";
    ASSERT_EQ(out.xAdv.size(), 5u);
    ASSERT_EQ(out.xOff.size(), 5u);
    ASSERT_EQ(out.yOff.size(), 5u);
    EXPECT_EQ(out.glyphIds[0], FT_Get_Char_Index(face, 0x03A9u));
    EXPECT_EQ(out.glyphIds[1], FT_Get_Char_Index(face, 0x03B4u));
    EXPECT_EQ(out.glyphIds[2], FT_Get_Char_Index(face, '-'));
    EXPECT_EQ(out.glyphIds[3], 0u) << "alef draws the missing-glyph box";
    EXPECT_EQ(out.glyphIds[4], 0u) << "bet draws the missing-glyph box";
    EXPECT_FLOAT_EQ(out.xAdv[3], missingAdvanceAtlas);

    ShapingOutput separator;
    Detail::ShapeCodePointsWithoutShaper(face, "H\xE2\x80\xA8H", 2.0f, separator);
    ASSERT_EQ(separator.glyphIds.size(), 3u);
    EXPECT_EQ(separator.glyphIds[1], kHiddenGlyphId);
    EXPECT_FLOAT_EQ(separator.xAdv[1], missingAdvanceAtlas + 2.0f)
        << "a hidden separator keeps the advance HarfBuzz gives it, and its letter-spacing";
}

TEST(FontAtlasMissingGlyphTests, NoShaperPathDrawsASpaceTheFaceLacksAsTheShaperDoes)
{
    FontAtlas atlas;
    ASSERT_TRUE(LoadStagedFont("Roboto-Regular.ttf", atlas));
    FT_Face face = Detail::FontAtlasTestAccess::Face(atlas);
    ASSERT_EQ(FT_Get_Char_Index(face, 0x3000u), 0u) << "the test needs a space separator that Roboto lacks";

    const char32_t kSpaceSeparators[] = {0x2000, 0x2001, 0x2002, 0x2003, 0x2004, 0x2005, 0x2006, 0x2007,
                                         0x2008, 0x2009, 0x200A, 0x202F, 0x205F, 0x3000};
    int lacking = 0;
    for (const char32_t codePoint : kSpaceSeparators)
    {
        if (FT_Get_Char_Index(face, static_cast<FT_ULong>(codePoint)) != 0)
            continue;
        ++lacking;
        SCOPED_TRACE(static_cast<unsigned>(codePoint));
        // The code point as UTF-8 (all of them are three bytes).
        const char utf8[] = {static_cast<char>(0xE0 | (codePoint >> 12)),
                             static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)),
                             static_cast<char>(0x80 | (codePoint & 0x3F)), '\0'};

        ShapingOutput shaped;
        Detail::FontAtlasTestAccess::ShapeGlyphs(atlas, utf8, static_cast<float>(kAtlasPx), shaped);
        ASSERT_EQ(shaped.xAdv.size(), 1u);
        ShapingOutput unshaped;
        Detail::ShapeCodePointsWithoutShaper(face, utf8, 0.0f, unshaped);
        ASSERT_EQ(unshaped.glyphIds.size(), 1u);
        EXPECT_EQ(unshaped.glyphIds[0], kHiddenGlyphId) << "a space separator must not draw a box";
        EXPECT_NEAR(unshaped.xAdv[0], shaped.xAdv[0], 1.0f) << "the space keeps the advance the shaper gives it";

        FontAtlas::ShapeResult drawn;
        atlas.ShapeText(utf8, kRenderPx, drawn);
        EXPECT_TRUE(drawn.glyphs.empty()) << "with the shaper the space draws nothing too";
    }
    EXPECT_GT(lacking, 0);
}

TEST(FontAtlasMissingGlyphTests, ExemptFillersDrawFaceGlyphOnShaperAndNoShaperPaths)
{
    std::vector<uint8_t> bytes = ReadStagedFont("Roboto-Regular.ttf");
    FontAtlas baseAtlas;
    ASSERT_TRUE(!bytes.empty() && baseAtlas.LoadFontBytes(bytes.data(), bytes.size(), kAtlasPx));
    FT_Face baseFace = Detail::FontAtlasTestAccess::Face(baseAtlas);
    const uint32_t glyphSpace = FT_Get_Char_Index(baseFace, ' ');
    const uint32_t glyphH = FT_Get_Char_Index(baseFace, 'H');
    ASSERT_NE(glyphSpace, 0u);
    ASSERT_NE(glyphH, 0u);

    // Map space, 'H', two real default-ignorables (U+00AD, U+200D), and all eight exempted fillers.
    const std::array<CmapEntry, 12> kMappings = {{
        {0x0020u, glyphSpace},
        {0x0048u, glyphH},
        {0x00ADu, glyphH},
        {0x115Fu, glyphH},
        {0x1160u, glyphH},
        {0x200Du, glyphH},
        {0x3164u, glyphH},
        {0xFFA0u, glyphH},
        {0x1BCA0u, glyphH},
        {0x1BCA1u, glyphH},
        {0x1BCA2u, glyphH},
        {0x1BCA3u, glyphH},
    }};
    ASSERT_TRUE(ReplaceCmapWithFormat12(bytes, kMappings));

    FontAtlas atlas;
    ASSERT_TRUE(atlas.LoadFontBytes(bytes.data(), bytes.size(), kAtlasPx));
    FT_Face face = Detail::FontAtlasTestAccess::Face(atlas);

    const float hWidthPx = atlas.MeasureUtf8("H", kRenderPx).width;
    ASSERT_GT(hWidthPx, 0.0f);

    for (const char32_t codePoint : kHarfBuzzExemptFillers)
    {
        SCOPED_TRACE(static_cast<unsigned>(codePoint));
        ASSERT_EQ(FT_Get_Char_Index(face, static_cast<FT_ULong>(codePoint)), glyphH);
        const std::string utf8 = EncodeCodePointUtf8(codePoint);

        ShapingOutput shaped;
        Detail::FontAtlasTestAccess::ShapeGlyphs(atlas, utf8, static_cast<float>(kAtlasPx), shaped);
        ASSERT_EQ(shaped.glyphIds.size(), 1u);
        EXPECT_EQ(shaped.glyphIds[0], glyphH) << "shaper keeps the face glyph for an exempted filler";
        EXPECT_GT(shaped.xAdv[0], 0.0f);

        const Detail::UnshapedGlyph unshaped = Detail::LookUpGlyphWithoutShaper(face, codePoint);
        EXPECT_EQ(unshaped.GlyphId, glyphH) << "no-shaper path keeps the face glyph for an exempted filler";
        EXPECT_EQ(unshaped.GlyphId, shaped.glyphIds[0]);
        EXPECT_NEAR(unshaped.AdvanceAtlas, shaped.xAdv[0], 1.0f);

        FontAtlas::ShapeResult drawn;
        atlas.ShapeText(utf8, kRenderPx, drawn);
        EXPECT_EQ(drawn.glyphs.size(), 1u);
        EXPECT_NEAR(drawn.metrics.width, hWidthPx, 1e-3f);
        EXPECT_NEAR(atlas.MeasureUtf8(utf8, kRenderPx).width, drawn.metrics.width, 1e-3f);
    }

    // Real default-ignorables stay hidden with zero advance even when the face maps them to a glyph.
    for (const char32_t codePoint : {U'\u00AD', U'\u200D'})
    {
        SCOPED_TRACE(static_cast<unsigned>(codePoint));
        ASSERT_EQ(FT_Get_Char_Index(face, static_cast<FT_ULong>(codePoint)), glyphH);
        const std::string utf8 = EncodeCodePointUtf8(codePoint);

        const Detail::UnshapedGlyph unshaped = Detail::LookUpGlyphWithoutShaper(face, codePoint);
        EXPECT_EQ(unshaped.GlyphId, kHiddenGlyphId);
        EXPECT_FLOAT_EQ(unshaped.AdvanceAtlas, 0.0f);

        FontAtlas::ShapeResult drawn;
        atlas.ShapeText(utf8, kRenderPx, drawn);
        EXPECT_TRUE(drawn.glyphs.empty());
        EXPECT_FLOAT_EQ(drawn.metrics.width, 0.0f);
        EXPECT_FLOAT_EQ(atlas.MeasureUtf8(utf8, kRenderPx).width, 0.0f);
    }
}

TEST(FontAtlasMissingGlyphTests, ExemptFillersMissingFromFaceMatchShaperAndNoShaperPaths)
{
    FontAtlas atlas;
    ASSERT_TRUE(LoadStagedFont("Roboto-Regular.ttf", atlas));
    FT_Face face = Detail::FontAtlasTestAccess::Face(atlas);
    const float missingAdvancePx = MissingGlyphAdvancePx(atlas);
    ASSERT_GT(missingAdvancePx, 0.0f);

    for (const char32_t codePoint : kHarfBuzzExemptFillers)
    {
        SCOPED_TRACE(static_cast<unsigned>(codePoint));
        ASSERT_EQ(FT_Get_Char_Index(face, static_cast<FT_ULong>(codePoint)), 0u);
        const std::string utf8 = EncodeCodePointUtf8(codePoint);

        ShapingOutput shaped;
        Detail::FontAtlasTestAccess::ShapeGlyphs(atlas, utf8, static_cast<float>(kAtlasPx), shaped);
        ASSERT_EQ(shaped.glyphIds.size(), 1u);
        EXPECT_EQ(shaped.glyphIds[0], kHiddenGlyphId) << "missing exempted filler hides glyph 0 as an invisible code point";
        EXPECT_GT(shaped.xAdv[0], 0.0f);

        ShapingOutput unshaped;
        Detail::ShapeCodePointsWithoutShaper(face, utf8, 0.0f, unshaped);
        ASSERT_EQ(unshaped.glyphIds.size(), 1u);
        EXPECT_EQ(unshaped.glyphIds[0], kHiddenGlyphId) << "no-shaper path hides missing exempted filler";
        EXPECT_EQ(unshaped.glyphIds[0], shaped.glyphIds[0]);
        EXPECT_GT(unshaped.xAdv[0], 0.0f);
        EXPECT_NEAR(unshaped.xAdv[0], shaped.xAdv[0], 1.0f);

        FontAtlas::ShapeResult drawn;
        atlas.ShapeText(utf8, kRenderPx, drawn);
        EXPECT_TRUE(drawn.glyphs.empty()) << "missing exempted filler leaves a blank gap instead of a missing-glyph box";
        EXPECT_NEAR(drawn.metrics.width, missingAdvancePx, 0.05f);
        EXPECT_NEAR(atlas.MeasureUtf8(utf8, kRenderPx).width, drawn.metrics.width, 1e-3f);
    }
}

TEST(FontAtlasMissingGlyphTests, ZeroAdvanceGlyph0DrawsHalfEmFallbackBoxAndMatchesMeasureAndCaret)
{
    constexpr float kFallbackAdvanceEm = 0.5f;
    std::vector<uint8_t> bytes = ReadStagedFont("Roboto-Regular.ttf");
    ASSERT_TRUE(SetMissingGlyphAdvance(bytes, 0));

    FontAtlas atlas;
    ASSERT_TRUE(atlas.LoadFontBytes(bytes.data(), bytes.size(), kAtlasPx));
    FT_Face face = Detail::FontAtlasTestAccess::Face(atlas);
    ASSERT_EQ(face->units_per_EM, 2048);
    FT_Fixed rawAdvance = -1;
    ASSERT_EQ(FT_Get_Advance(face, 0, FT_LOAD_NO_SCALE, &rawAdvance), 0);
    ASSERT_EQ(rawAdvance, 0) << "the patched zero advance did not load";
    ASSERT_FALSE(atlas.HasGlyph(0x05D0u));
    ASSERT_FALSE(atlas.HasGlyph(0x4E2Du));
    ASSERT_FALSE(atlas.HasGlyph(0x4E2Eu));

    Detail::MissingGlyphBoxOutline nullBox;
    EXPECT_FALSE(Detail::BuildMissingGlyphBoxOutline(nullptr, nullBox));

    Detail::MissingGlyphBoxOutline box;
    ASSERT_TRUE(Detail::BuildMissingGlyphBoxOutline(face, box))
        << "a zero-advance glyph 0 must still build a fallback missing-glyph box";
    EXPECT_EQ(box.Points[0].x, 154) << "0.075 em side inset inside 0.5 em (1024-unit) fallback advance";
    EXPECT_EQ(box.Points[2].x, 870);
    EXPECT_GT(box.Points[2].x - box.Points[0].x, 0);
    EXPECT_GT(box.Points[4].x, box.Points[0].x);
    EXPECT_LT(box.Points[5].x, box.Points[3].x);
    EXPECT_LT(box.Points[4].x, box.Points[5].x) << "the fallback box must remain hollow";
    const float holeEm =
        static_cast<float>(box.Points[5].x - box.Points[4].x) / static_cast<float>(face->units_per_EM);

    // Single missing RTL letter: visible box, half-em advance, measure and caret agree.
    {
        const float expectedAdvPx = kFallbackAdvanceEm * kRenderPx;
        const float insetPx = kBoxSideInsetEm * kRenderPx;
        FontAtlas::ShapeResult single;
        atlas.ShapeText(kAlef, kRenderPx, single);
        ASSERT_EQ(single.glyphs.size(), 1u);
        EXPECT_FALSE(single.glyphs[0].isColor);
        EXPECT_GT(single.glyphs[0].width, 1.0f);
        EXPECT_GT(single.glyphs[0].height, 1.0f);
        EXPECT_NEAR(single.metrics.width, expectedAdvPx, 0.05f);
        EXPECT_NEAR(single.glyphs[0].x, insetPx, 0.05f);
        EXPECT_NEAR(single.glyphs[0].width, expectedAdvPx - 2.0f * insetPx, 0.05f);
        EXPECT_NEAR(single.glyphs[0].y + single.glyphs[0].height, single.metrics.baseline, 0.05f);

        const FontAtlas::MeasureResult measured = atlas.MeasureText(kAlef, kRenderPx);
        EXPECT_NEAR(measured.metrics.width, single.metrics.width, 1e-3f);
        ASSERT_EQ(measured.caretXByByte.size(), 3u);
        EXPECT_NEAR(measured.caretXByByte[0], 0.0f, 1e-4f);
        EXPECT_NEAR(measured.caretXByByte[1], 0.0f, 1e-4f);
        EXPECT_NEAR(measured.caretXByByte[2], single.metrics.width, 1e-3f);
    }

    // Three consecutive missing RTL Hebrew letters at editor and large sizes, plus letter-spacing.
    constexpr const char* kThreeHebrew = "\xD7\x90\xD7\x91\xD7\x92";
    for (const float pixelSize : {11.0f, kRenderPx})
    {
        SCOPED_TRACE(std::string("RTL zero-advance at ") + std::to_string(pixelSize) + " px");
        const float expectedAdvPx = kFallbackAdvanceEm * pixelSize;
        FontAtlas::ShapeResult shaped;
        atlas.ShapeText(kThreeHebrew, pixelSize, shaped);
        EXPECT_TRUE(shaped.metrics.isRightToLeft);
        ASSERT_EQ(shaped.glyphs.size(), 3u);
        EXPECT_NEAR(shaped.metrics.width, 3.0f * expectedAdvPx, 0.05f);
        EXPECT_GT(holeEm * pixelSize, kTextFilterEdgeRampPx);
        for (size_t i = 0; i + 1 < shaped.glyphs.size(); ++i)
        {
            const float gapPx = shaped.glyphs[i + 1].x - (shaped.glyphs[i].x + shaped.glyphs[i].width);
            EXPECT_GT(gapPx, kTextFilterEdgeRampPx) << "neighbor boxes must stay visibly separated";
            EXPECT_NEAR(shaped.glyphs[i + 1].x - shaped.glyphs[i].x, expectedAdvPx, 0.05f);
        }

        const FontAtlas::MeasureResult measured = atlas.MeasureText(kThreeHebrew, pixelSize);
        EXPECT_TRUE(measured.metrics.isRightToLeft);
        EXPECT_NEAR(measured.metrics.width, shaped.metrics.width, 1e-3f);
        ASSERT_EQ(measured.caretXByByte.size(), 7u);
        EXPECT_NEAR(measured.caretXByByte[0], 0.0f, 1e-4f);
        EXPECT_NEAR(measured.caretXByByte[2], expectedAdvPx, 1e-3f);
        EXPECT_NEAR(measured.caretXByByte[4], 2.0f * expectedAdvPx, 1e-3f);
        EXPECT_NEAR(measured.caretXByByte[6], shaped.metrics.width, 1e-3f);
    }
    {
        constexpr float kLetterSpacingPx = 2.0f;
        const float expectedTotalPx = 3.0f * (kFallbackAdvanceEm * kRenderPx + kLetterSpacingPx);
        FontAtlas::ShapeResult tracked;
        atlas.ShapeText(kThreeHebrew, kRenderPx, tracked, 0xFF000000u, kLetterSpacingPx);
        ASSERT_EQ(tracked.glyphs.size(), 3u);
        EXPECT_NEAR(tracked.metrics.width, expectedTotalPx, 0.05f);
        const FontAtlas::MeasureResult measuredTracked = atlas.MeasureText(kThreeHebrew, kRenderPx, kLetterSpacingPx);
        EXPECT_NEAR(measuredTracked.metrics.width, tracked.metrics.width, 1e-3f);
        ASSERT_EQ(measuredTracked.caretXByByte.size(), 7u);
        EXPECT_NEAR(measuredTracked.caretXByByte.back(), tracked.metrics.width, 1e-3f);
    }

    // Pure LTR run containing missing CJK characters: ShapeText, MeasureUtf8 and caret map agree.
    {
        constexpr const char* kLtrWithMissing = "H\xE4\xB8\xAD\xE4\xB8\xAEH";
        const float expectedAdvPx = kFallbackAdvanceEm * kRenderPx;
        const float widthH = atlas.MeasureUtf8("H", kRenderPx).width;
        ASSERT_GT(widthH, 0.0f);

        FontAtlas::ShapeResult shaped;
        atlas.ShapeText(kLtrWithMissing, kRenderPx, shaped);
        EXPECT_FALSE(shaped.metrics.isRightToLeft);
        ASSERT_EQ(shaped.glyphs.size(), 4u);
        EXPECT_GT(shaped.glyphs[1].width, 1.0f);
        EXPECT_GT(shaped.glyphs[2].width, 1.0f);
        EXPECT_GT(shaped.glyphs[2].x - (shaped.glyphs[1].x + shaped.glyphs[1].width), kTextFilterEdgeRampPx);
        EXPECT_NEAR(shaped.glyphs[2].x - shaped.glyphs[1].x, expectedAdvPx, 0.05f);
        EXPECT_NEAR(shaped.metrics.width, 2.0f * widthH + 2.0f * expectedAdvPx, 0.05f);

        const FontAtlas::MeasureResult measured = atlas.MeasureText(kLtrWithMissing, kRenderPx);
        EXPECT_FALSE(measured.metrics.isRightToLeft);
        EXPECT_NEAR(measured.metrics.width, shaped.metrics.width, 1e-3f);
        ASSERT_EQ(measured.caretXByByte.size(), 9u);
        EXPECT_NEAR(measured.caretXByByte[0], 0.0f, 1e-4f);
        EXPECT_NEAR(measured.caretXByByte[1], widthH, 0.05f);
        EXPECT_NEAR(measured.caretXByByte[4], widthH + expectedAdvPx, 0.05f);
        EXPECT_NEAR(measured.caretXByByte[7], widthH + 2.0f * expectedAdvPx, 0.05f);
        EXPECT_NEAR(measured.caretXByByte[8], shaped.metrics.width, 1e-3f);
    }

    // Tail caret map after a newline exercises paragraph-sliced cluster offsets on LTR and RTL runs.
    {
        const std::string multiPara = "abc\n\xE4\xB8\xAD\xD7\x90";
        const float expectedAdvPx = kFallbackAdvanceEm * kRenderPx;
        std::vector<float> tailCaret;
        ASSERT_TRUE(atlas.BuildCaretMapUtf8(multiPara, kRenderPx, tailCaret, 0.0f, 4u));
        ASSERT_EQ(tailCaret.size(), 6u);
        EXPECT_NEAR(tailCaret[0], 0.0f, 1e-4f);
        EXPECT_NEAR(tailCaret[3], expectedAdvPx, 1e-3f);
        EXPECT_NEAR(tailCaret[5], 2.0f * expectedAdvPx, 1e-3f);
    }

    // Invisible code points (default-ignorables, LF, line/paragraph separators, unmapped Hangul filler)
    // still draw nothing and take zero advance on a face with zero-advance glyph 0.
    const std::array<char32_t, 7> kInvisibleOnZeroAdvance = {
        0x000Au, // line feed
        0x00ADu, // soft hyphen (default-ignorable)
        0x115Fu, // unmapped Hangul filler (exempt from shaper hide, still invisible when missing)
        0x200Bu, // zero-width space (default-ignorable)
        0x200Du, // zero-width joiner (default-ignorable)
        0x2028u, // line separator
        0x2029u, // paragraph separator
    };
    for (const char32_t codePoint : kInvisibleOnZeroAdvance)
    {
        SCOPED_TRACE(static_cast<unsigned>(codePoint));
        const std::string utf8 = EncodeCodePointUtf8(codePoint);
        FontAtlas::ShapeResult shaped;
        atlas.ShapeText(utf8, kRenderPx, shaped);
        EXPECT_TRUE(shaped.glyphs.empty()) << "invisible code point must not draw a missing-glyph box";
        EXPECT_FLOAT_EQ(shaped.metrics.width, 0.0f);
        const FontAtlas::MeasureResult measured = atlas.MeasureText(utf8, kRenderPx);
        EXPECT_FLOAT_EQ(measured.metrics.width, 0.0f);
        ASSERT_EQ(measured.caretXByByte.size(), utf8.size() + 1u);
        EXPECT_FLOAT_EQ(measured.caretXByByte.back(), 0.0f);
    }
}

TEST(FontAtlasMissingGlyphTests, ZeroAdvanceGlyph0NoShaperPathUsesFallbackOnlyForVisibleMissingGlyphs)
{
    constexpr float kFallbackAdvanceEm = 0.5f;
    std::vector<uint8_t> bytes = ReadStagedFont("Roboto-Regular.ttf");
    ASSERT_TRUE(SetMissingGlyphAdvance(bytes, 0));

    FontAtlas atlas;
    ASSERT_TRUE(atlas.LoadFontBytes(bytes.data(), bytes.size(), kAtlasPx));
    FT_Face face = Detail::FontAtlasTestAccess::Face(atlas);
    const float fallbackAtlas = kFallbackAdvanceEm * static_cast<float>(kAtlasPx);

    // Missing visible characters (including C0 controls outside tab/LF/CR per CSS Text 3) get glyph 0
    // and the half-em fallback advance.
    const std::array<char32_t, 4> kVisibleMissing = {0x05D0u, 0x4E2Du, 0x0001u, 0x000Cu};
    for (const char32_t codePoint : kVisibleMissing)
    {
        SCOPED_TRACE(static_cast<unsigned>(codePoint));
        ASSERT_EQ(FT_Get_Char_Index(face, static_cast<FT_ULong>(codePoint)), 0u);
        const Detail::UnshapedGlyph glyph = Detail::LookUpGlyphWithoutShaper(face, codePoint);
        EXPECT_EQ(glyph.GlyphId, 0u);
        EXPECT_FLOAT_EQ(glyph.AdvanceAtlas, fallbackAtlas);
    }

    ShapingOutput unshaped;
    Detail::ShapeCodePointsWithoutShaper(face, "\xD7\x90\xD7\x91\xD7\x92", 2.0f, unshaped);
    ASSERT_EQ(unshaped.glyphIds.size(), 3u);
    for (size_t i = 0; i < 3u; ++i)
    {
        EXPECT_EQ(unshaped.glyphIds[i], 0u);
        EXPECT_FLOAT_EQ(unshaped.xAdv[i], fallbackAtlas + 2.0f);
    }

    // Invisible code points (default-ignorables, LF, line/paragraph separators, unmapped Hangul filler)
    // keep kHiddenGlyphId and 0.0f advance.
    const std::array<char32_t, 7> kInvisible = {0x000Au, 0x00ADu, 0x115Fu, 0x200Bu, 0x200Du, 0x2028u, 0x2029u};
    for (const char32_t codePoint : kInvisible)
    {
        SCOPED_TRACE(static_cast<unsigned>(codePoint));
        const Detail::UnshapedGlyph glyph = Detail::LookUpGlyphWithoutShaper(face, codePoint);
        EXPECT_EQ(glyph.GlyphId, kHiddenGlyphId);
        EXPECT_FLOAT_EQ(glyph.AdvanceAtlas, 0.0f);
    }

    // Missing space separators still take HarfBuzz's fallback space advance and stay hidden.
    const Detail::UnshapedGlyph ideographicSpace = Detail::LookUpGlyphWithoutShaper(face, 0x3000u);
    EXPECT_EQ(ideographicSpace.GlyphId, kHiddenGlyphId);
    EXPECT_FLOAT_EQ(ideographicSpace.AdvanceAtlas, static_cast<float>(kAtlasPx));
}

#if defined(GE_HAVE_HARFBUZZ)
TEST(FontAtlasMissingGlyphTests, MissingCombiningMarkZeroedByShaperKeepsZeroAdvanceOnPositiveGlyph0Face)
{
    FontAtlas atlas;
    ASSERT_TRUE(LoadStagedFont("RobotoMono-Regular.ttf", atlas));
    ASSERT_FALSE(atlas.HasGlyph(0x0360u)) << "the test needs a combining mark that Roboto Mono lacks";
    ASSERT_GT(MissingGlyphAdvancePx(atlas), 0.0f) << "Roboto Mono's own glyph 0 has positive advance";

    constexpr const char* kWithMark = "a\xCD\xA0" "b"; // a + U+0360 + b
    const float abWidthPx = atlas.MeasureUtf8("ab", kRenderPx).width;
    ASSERT_GT(abWidthPx, 0.0f);
    std::vector<float> abCaret;
    ASSERT_TRUE(atlas.BuildCaretMapUtf8("ab", kRenderPx, abCaret));
    ASSERT_EQ(abCaret.size(), 3u);

    ShapingOutput shaped;
    Detail::FontAtlasTestAccess::ShapeGlyphs(atlas, kWithMark, static_cast<float>(kAtlasPx), shaped);
    ASSERT_EQ(shaped.glyphIds.size(), 3u);
    EXPECT_EQ(shaped.glyphIds[1], 0u) << "missing combining mark resolves to glyph 0";
    EXPECT_FLOAT_EQ(shaped.xAdv[1], 0.0f) << "HarfBuzz-zeroed combining mark must not get the half-em fallback";

    FontAtlas::ShapeResult drawn;
    atlas.ShapeText(kWithMark, kRenderPx, drawn);
    EXPECT_NEAR(drawn.metrics.width, abWidthPx, 1e-3f);

    const FontAtlas::MeasureResult measured = atlas.MeasureText(kWithMark, kRenderPx);
    EXPECT_NEAR(measured.metrics.width, abWidthPx, 1e-3f);

    std::vector<float> caret;
    ASSERT_TRUE(atlas.BuildCaretMapUtf8(kWithMark, kRenderPx, caret));
    ASSERT_EQ(caret.size(), 5u);
    EXPECT_NEAR(caret[0], 0.0f, 1e-4f);
    EXPECT_NEAR(caret[1] - caret[0], 0.0f, 1e-4f) << "caret step at the mark's byte must be 0.0f";
    EXPECT_NEAR(caret[2], 0.0f, 1e-4f);
    EXPECT_NEAR(caret[3], abCaret[1], 1e-3f) << "combining mark adds 0.0f before 'b'";
    EXPECT_NEAR(caret[4], abCaret[2], 1e-3f);
    EXPECT_FLOAT_EQ(Detail::ResolveMissingGlyphAdvanceAtlas(nullptr, 0u, 0.0f), 0.0f);
    EXPECT_FLOAT_EQ(Detail::ResolveMissingGlyphAdvanceAtlas(nullptr, 0u, -1.0f), -1.0f);
}
#endif // GE_HAVE_HARFBUZZ

#endif // GE_HAVE_FREETYPE

TEST(FontAtlasMissingGlyphTests, HarfBuzzExemptFillersAreNotHiddenByShaperButStayInvisibleWhenMissing)
{
    for (const char32_t codePoint : kHarfBuzzExemptFillers)
    {
        SCOPED_TRACE(static_cast<unsigned>(codePoint));
        EXPECT_FALSE(Detail::IsHiddenByShaperCodePoint(codePoint));
        EXPECT_TRUE(Detail::IsDefaultIgnorableCodePoint(codePoint));
        EXPECT_TRUE(Detail::IsInvisibleCodePoint(codePoint));
    }

    const std::array<char32_t, 8> kNeighborsOutside = {
        0x115E, 0x1161, 0x3163, 0x3165, 0xFF9F, 0xFFA1, 0x1BC9F, 0x1BCA4,
    };
    for (const char32_t codePoint : kNeighborsOutside)
    {
        SCOPED_TRACE(static_cast<unsigned>(codePoint));
        EXPECT_FALSE(Detail::IsHiddenByShaperCodePoint(codePoint));
        EXPECT_FALSE(Detail::IsDefaultIgnorableCodePoint(codePoint));
        EXPECT_FALSE(Detail::IsInvisibleCodePoint(codePoint));
    }

    const std::array<char32_t, 24> kStillIgnorable = {
        0x00AD, 0x034F, 0x061C, 0x17B4, 0x17B5, 0x180B, 0x180E, 0x180F,
        0x200B, 0x200D, 0x202A, 0x2060, 0x2065, 0xFE00, 0xFE0F, 0xFEFF,
        0xFFF0, 0xFFF8, 0x1D173, 0x1D17A, 0xE0000, 0xE0020, 0xE0100, 0xE0FFF,
    };
    for (const char32_t codePoint : kStillIgnorable)
    {
        SCOPED_TRACE(static_cast<unsigned>(codePoint));
        EXPECT_TRUE(Detail::IsHiddenByShaperCodePoint(codePoint));
        EXPECT_TRUE(Detail::IsDefaultIgnorableCodePoint(codePoint));
        EXPECT_TRUE(Detail::IsInvisibleCodePoint(codePoint));
    }
}

TEST(FontAtlasMissingGlyphTests, HiddenByShaperMatchesHarfBuzzDefaultIgnorableAcrossAllCodePoints)
{
    // Exact is_default_ignorable ranges in HarfBuzz 14.5.0 (hb-unicode.hh).
    auto isHarfBuzzDefaultIgnorable = [](char32_t cp) -> bool {
        return cp == 0x00ADu || cp == 0x034Fu || cp == 0x061Cu || (cp >= 0x17B4u && cp <= 0x17B5u) ||
               (cp >= 0x180Bu && cp <= 0x180Fu) || (cp >= 0x200Bu && cp <= 0x200Fu) ||
               (cp >= 0x202Au && cp <= 0x202Eu) || (cp >= 0x2060u && cp <= 0x206Fu) ||
               (cp >= 0xFE00u && cp <= 0xFE0Fu) || cp == 0xFEFFu || (cp >= 0xFFF0u && cp <= 0xFFF8u) ||
               (cp >= 0x1D173u && cp <= 0x1D17Au) || (cp >= 0xE0000u && cp <= 0xE0FFFu);
    };
    auto isExemptFiller = [](char32_t cp) -> bool {
        return std::find(kHarfBuzzExemptFillers.begin(), kHarfBuzzExemptFillers.end(), cp) !=
               kHarfBuzzExemptFillers.end();
    };

    uint32_t hiddenDiffs = 0;
    uint32_t defaultIgnorableDiffs = 0;
    uint32_t hiddenCount = 0;
    uint32_t defaultIgnorableCount = 0;
    char32_t firstHiddenDiff = 0;
    char32_t firstDefaultIgnorableDiff = 0;

    for (char32_t cp = 0; cp <= 0x10FFFFu; ++cp)
    {
        const bool expectedHidden = isHarfBuzzDefaultIgnorable(cp);
        const bool expectedDefaultIgnorable = expectedHidden || isExemptFiller(cp);
        const bool actualHidden = Detail::IsHiddenByShaperCodePoint(cp);
        const bool actualDefaultIgnorable = Detail::IsDefaultIgnorableCodePoint(cp);

        if (actualHidden)
            ++hiddenCount;
        if (actualDefaultIgnorable)
            ++defaultIgnorableCount;
        if (actualHidden != expectedHidden)
        {
            if (hiddenDiffs == 0)
                firstHiddenDiff = cp;
            ++hiddenDiffs;
        }
        if (actualDefaultIgnorable != expectedDefaultIgnorable)
        {
            if (defaultIgnorableDiffs == 0)
                firstDefaultIgnorableDiff = cp;
            ++defaultIgnorableDiffs;
        }
    }

    EXPECT_EQ(hiddenDiffs, 0u) << "first mismatch at U+" << std::hex << static_cast<uint32_t>(firstHiddenDiff);
    EXPECT_EQ(hiddenCount, 4166u);
    EXPECT_EQ(defaultIgnorableDiffs, 0u)
        << "first mismatch at U+" << std::hex << static_cast<uint32_t>(firstDefaultIgnorableDiff);
    EXPECT_EQ(defaultIgnorableCount, 4174u);
}
