#include "Platform/Shell.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Text/FTUtils.h"
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include <gtest/gtest.h>
using GameEngine::Rendering::Text::FreeTypeLib;
using GameEngine::Rendering::Text::FreeTypeFace;

// Roboto-Regular, staged beside the executable by Tests/Rendering/CMakeLists.txt on every platform.
static std::string StagedFontPath()
{
    return (GameEngine::Platform::GetExecutablePath().parent_path() /
            "TestData/Text/Roboto-Regular.ttf").string();
}

#if defined(GE_HAVE_FREETYPE)
// FreeType metrics are 26.6 fixed point: 64 units per pixel.
constexpr float kFixedPointUnitsPerPixel = 64.0f;

// Sum of the horizontal advances of the text's glyphs, in pixels.
static float MeasureAdvanceWidth(FT_Face face, const char* text)
{
    float width = 0.0f;
    for (const char* character = text; *character; ++character)
    {
        if (FT_Load_Char(face, static_cast<unsigned char>(*character), FT_LOAD_DEFAULT) == 0)
            width += face->glyph->advance.x / kFixedPointUnitsPerPixel;
    }
    return width;
}
#endif

TEST(TextCoreMetrics, WidthIncreasesWithMoreCharacters)
{
#if !defined(GE_HAVE_FREETYPE)
    GTEST_SKIP() << "FreeType not available";
#else
    const std::string font = StagedFontPath();
    ASSERT_TRUE(std::filesystem::exists(font)) << font << " is not staged";

    FreeTypeLib lib; ASSERT_TRUE(lib.Init());
    const std::vector<uint8_t> bytes = GameEngine::Rendering::Utils::ReadFile(font);
    FreeTypeFace face; ASSERT_TRUE(face.NewMemoryFace(lib.Lib(), bytes.data(), bytes.size()));
    face.SetPixelSizes(32);

    const float shortWidth = MeasureAdvanceWidth(face.Face(), "Hi");
    const float longWidth = MeasureAdvanceWidth(face.Face(), "Hiii");
    EXPECT_GT(longWidth, shortWidth);
#endif
}

TEST(TextCoreMetrics, HeightRoughlyEqualsFontSize)
{
#if !defined(GE_HAVE_FREETYPE)
    GTEST_SKIP() << "FreeType not available";
#else
    const std::string font = StagedFontPath();
    ASSERT_TRUE(std::filesystem::exists(font)) << font << " is not staged";

    FreeTypeLib lib; ASSERT_TRUE(lib.Init());
    const std::vector<uint8_t> bytes = GameEngine::Rendering::Utils::ReadFile(font);
    FreeTypeFace face; ASSERT_TRUE(face.NewMemoryFace(lib.Lib(), bytes.data(), bytes.size()));
    face.SetPixelSizes(48);
    float lineHeight = 0.0f;
    if (face.Face()->size)
        lineHeight = face.Face()->size->metrics.height / kFixedPointUnitsPerPixel;
    else
        lineHeight = (face.Face()->ascender - face.Face()->descender) / kFixedPointUnitsPerPixel;
    // Roboto-Regular: ascender 2146, descender -555, line gap 0 at 2048 units per em, so 63.3 px at 48 px.
    EXPECT_GT(lineHeight, 30.0f);
    EXPECT_LT(lineHeight, 80.0f);
#endif
}

