#pragma once

// The colors, the render and the pixel checks that the joined-shape composite tests share.

#include "IsolatedUIFixture.h"
#include "UIPixelReadback.h"

#include "Types/Color.h"
#include "UI/UITargetSpace.h"

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine::JoinedShapeTesting
{

// The game card's colors: the fill at 0.64 and the border at 0.13 alpha, bytes 163 and 33.
constexpr ColorSRGB kBackdrop = {64.0f / 255.0f, 128.0f / 255.0f, 192.0f / 255.0f, 1.0f};
constexpr ColorSRGB kFill = {13.0f / 255.0f, 15.0f / 255.0f, 19.0f / 255.0f, 163.0f / 255.0f};
constexpr ColorSRGB kStroke = {1.0f, 1.0f, 1.0f, 33.0f / 255.0f};
constexpr char kCardPaint[] = "background-color: rgba(13, 15, 19, 0.64); border-style: solid; "
                              "border-width: 2px; border-color: rgba(255, 255, 255, 0.13);";
constexpr char kRootCss[] = "#root { width: 800px; height: 600px; background-color: #4080c0; }\n";

constexpr float kScales[] = {1.0f, 1.25f, 1.5f};

inline ColorSRGB Over(const ColorSRGB& source, const ColorSRGB& below)
{
    const float a = source.a;
    return {source.r * a + below.r * (1.0f - a), source.g * a + below.g * (1.0f - a),
            source.b * a + below.b * (1.0f - a), 1.0f};
}

inline ColorSRGB FillOnce()
{
    return Over(kFill, kBackdrop);
}

inline ColorSRGB StrokeOnce()
{
    return Over(kStroke, FillOnce());
}

inline bool IsNear(const UITesting::Rgb& pixel, const ColorSRGB& expected)
{
    constexpr float kQuantization = 1.0f;
    return std::abs(pixel.R - expected.r * 255.0f) <= kQuantization &&
           std::abs(pixel.G - expected.g * 255.0f) <= kQuantization &&
           std::abs(pixel.B - expected.b * 255.0f) <= kQuantization;
}

// The pixel at the logical point (x, y), at `scale`.
inline UITesting::Rgb At(const std::vector<uint8_t>& pixels, float scale, float x, float y)
{
    return UITesting::PixelAt(pixels, static_cast<uint32_t>(std::floor(x * scale)),
                              static_cast<uint32_t>(std::floor(y * scale)));
}

inline std::string Describe(const UITesting::Rgb& pixel)
{
    return std::to_string(static_cast<int>(pixel.R)) + ", " + std::to_string(static_cast<int>(pixel.G)) + ", " +
           std::to_string(static_cast<int>(pixel.B));
}

inline void ExpectColor(const std::vector<uint8_t>& pixels, float scale, float x, float y, const ColorSRGB& expected,
                        const std::string& what)
{
    const UITesting::Rgb pixel = At(pixels, scale, x, y);
    EXPECT_TRUE(IsNear(pixel, expected)) << what << " at (" << x << ", " << y << "): got " << Describe(pixel)
                                         << ", wanted " << expected.r * 255.0f << ", " << expected.g * 255.0f
                                         << ", " << expected.b * 255.0f;
}

inline std::string Trace(float scale)
{
    return "scale " + std::to_string(static_cast<int>(scale * 100.0f)) + "%";
}

// Renders what the fixture holds. Empty when the render failed.
inline std::vector<uint8_t> Render(UITesting::IsolatedUIFixture& fixture)
{
    std::vector<uint8_t> pixels = UITesting::RenderUiToBytes(fixture.Manager(), UI::UITargetSpace::EncodedSrgb());
    EXPECT_FALSE(pixels.empty()) << "the render produced no pixels";
    return pixels;
}

} // namespace GameEngine::JoinedShapeTesting
