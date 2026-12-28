#include "OceanParamsProbeTest.h"

#include "Types/Color.h"
#include "Types/ColorUtils.h"

#include <gtest/gtest.h>

#include <vector>

namespace
{
using GameEngine::ColorLinear;
namespace ColorUtils = GameEngine::ColorUtils;

// One row of the probe (water_crest_subsurface_probe.comp), std430 vec4.
struct Row
{
    float X, Y, Z, W;
};

// One case of the probe: the subsurface color, its share everywhere (Base) and toward the sun (SunGain), how far
// the view looks into the sun's light (SunLobe, 0..1), the sun's hue, the sky's light on the water, the sun's direct
// light and how much of it the shadows let through (Shadow, 0..1).
struct CrestCase
{
    ColorLinear Subsurface;
    float Base;
    ColorLinear SunHue;
    float SunGain;
    ColorLinear SkyLight;
    float SunLobe;
    ColorLinear SunLight;
    float Shadow;
};

constexpr ColorLinear kSubsurface{0.0885f, 0.497f, 0.456f};
constexpr ColorLinear kSunHue{1.0f, 0.95f, 0.9f};
constexpr float kBase = 0.2f;
constexpr float kSunGain = 1.0f;
constexpr float kPi = 3.14159265f;
constexpr ColorLinear kDark{0.0f, 0.0f, 0.0f};
// The sky's light on the sea and the direct light of the sun at a clear noon, and both under a full moon, in the
// engine's unitless radiance and irradiance.
constexpr ColorLinear kNoonSky{52.0f, 64.0f, 81.0f};
constexpr ColorLinear kMoonSky{0.00013f, 0.00016f, 0.0002f};
constexpr ColorLinear kNoonSun{493.0f, 468.0f, 444.0f};
constexpr ColorLinear kMoonSun{0.00123f, 0.00123f, 0.00123f};

ColorLinear ColorOf(const Row& row)
{
    return ColorLinear(row.X, row.Y, row.Z);
}

float LuminanceOf(const Row& row)
{
    return ColorUtils::LinearRec709Luminance(ColorOf(row));
}

class WaterCrestSubsurfaceShaderTest : public OceanParamsProbeTest
{
  protected:
    void SetUp() override { SetUpProbe("water_crest_subsurface_probe"); }

    // The light through the crests of every case. The probe binds no parameter block.
    std::vector<Row> Run(const std::vector<CrestCase>& cases)
    {
        std::vector<Row> input;
        for (const CrestCase& c : cases)
        {
            input.push_back({c.Subsurface.r, c.Subsurface.g, c.Subsurface.b, c.Base});
            input.push_back({c.SunHue.r, c.SunHue.g, c.SunHue.b, c.SunGain});
            input.push_back({c.SkyLight.r, c.SkyLight.g, c.SkyLight.b, c.SunLobe});
            input.push_back({c.SunLight.r, c.SunLight.g, c.SunLight.b, c.Shadow});
        }
        std::vector<Row> result(cases.size(), Row{-17.0f, -17.0f, -17.0f, -17.0f});
        Dispatch(nullptr, input.data(), input.size() * sizeof(Row), result.data(), result.size() * sizeof(Row));
        return result;
    }
};
} // namespace

// With no light on the sea, from the sky or from the sun, the crests give none, away from the sun and toward it.
TEST_F(WaterCrestSubsurfaceShaderTest, ASeaWithNoLightOnItHasNoLightInItsCrests)
{
    const std::vector<Row> light = Run({{kSubsurface, kBase, kSunHue, kSunGain, kDark, 0.0f, kDark, 1.0f},
                                        {kSubsurface, kBase, kSunHue, kSunGain, kDark, 1.0f, kDark, 1.0f}});
    for (const Row& row : light)
    {
        EXPECT_EQ(row.X, 0.0f);
        EXPECT_EQ(row.Y, 0.0f);
        EXPECT_EQ(row.Z, 0.0f);
    }
}

// The share toward the sun is the sun's own light through the crest: under a bright sky with no direct light a crest
// that faces the sun is no brighter than one that faces away, and with no base share it is dark.
TEST_F(WaterCrestSubsurfaceShaderTest, ABrightSkyWithNoDirectLightLightsNoCrestTowardTheSun)
{
    const std::vector<Row> light = Run({{kSubsurface, kBase, kSunHue, kSunGain, kNoonSky, 0.0f, kDark, 1.0f},
                                        {kSubsurface, kBase, kSunHue, kSunGain, kNoonSky, 1.0f, kDark, 1.0f},
                                        {kSubsurface, 0.0f, kSunHue, kSunGain, kNoonSky, 1.0f, kDark, 1.0f}});
    EXPECT_GT(LuminanceOf(light[0]), 0.0f);
    EXPECT_EQ(LuminanceOf(light[1]), LuminanceOf(light[0]));
    EXPECT_EQ(LuminanceOf(light[2]), 0.0f);
}

// A crest in shadow keeps the base share alone, and one in half shadow half of the share toward the sun.
TEST_F(WaterCrestSubsurfaceShaderTest, ACrestInShadowKeepsItsBaseShareAlone)
{
    const std::vector<Row> light = Run({{kSubsurface, kBase, kSunHue, kSunGain, kNoonSky, 0.0f, kNoonSun, 1.0f},
                                        {kSubsurface, kBase, kSunHue, kSunGain, kNoonSky, 1.0f, kNoonSun, 0.0f},
                                        {kSubsurface, kBase, kSunHue, kSunGain, kNoonSky, 1.0f, kNoonSun, 0.5f},
                                        {kSubsurface, kBase, kSunHue, kSunGain, kNoonSky, 1.0f, kNoonSun, 1.0f}});
    const float base = LuminanceOf(light[0]);
    const float lit = LuminanceOf(light[3]) - base;
    EXPECT_GT(base, 0.0f);
    EXPECT_GT(lit, 0.0f);
    EXPECT_EQ(LuminanceOf(light[1]), base);
    EXPECT_NEAR(LuminanceOf(light[2]) - base, 0.5f * lit, 1.0e-4f * lit);
}

// Each share follows its own light by day and by night: the base share is the same part of the sky's light under a
// moon as at noon, and the share toward the sun the same part of the direct light. Under a moon the crests are no
// brighter than the light on the sea, where a fixed radiance would be thousands of times that light.
TEST_F(WaterCrestSubsurfaceShaderTest, EachShareFollowsItsOwnLightByDayAndByNight)
{
    const float noonSky = ColorUtils::LinearRec709Luminance(kNoonSky);
    const float moonSky = ColorUtils::LinearRec709Luminance(kMoonSky);
    const float noonSun = ColorUtils::LinearRec709Luminance(kNoonSun);
    const float moonSun = ColorUtils::LinearRec709Luminance(kMoonSun);
    const std::vector<Row> light = Run({{kSubsurface, kBase, kSunHue, kSunGain, kNoonSky, 0.0f, kNoonSun, 1.0f},
                                        {kSubsurface, kBase, kSunHue, kSunGain, kMoonSky, 0.0f, kMoonSun, 1.0f},
                                        {kSubsurface, 0.0f, kSunHue, kSunGain, kNoonSky, 1.0f, kNoonSun, 1.0f},
                                        {kSubsurface, 0.0f, kSunHue, kSunGain, kMoonSky, 1.0f, kMoonSun, 1.0f}});
    const float noonBaseShare = LuminanceOf(light[0]) / noonSky;
    const float moonBaseShare = LuminanceOf(light[1]) / moonSky;
    EXPECT_GT(noonBaseShare, 0.05f);
    EXPECT_NEAR(moonBaseShare, noonBaseShare, 0.01f * noonBaseShare);
    const float noonLobeShare = LuminanceOf(light[2]) / noonSun;
    const float moonLobeShare = LuminanceOf(light[3]) / moonSun;
    EXPECT_GT(noonLobeShare, 0.05f);
    EXPECT_NEAR(moonLobeShare, noonLobeShare, 0.01f * noonLobeShare);
    EXPECT_LE(LuminanceOf(light[1]), moonSky);
    EXPECT_LE(LuminanceOf(light[3]), moonSun);
}

// The base share takes the sky's luminance and not its hue: two skies of one luminance and different hues light the
// crests alike.
TEST_F(WaterCrestSubsurfaceShaderTest, TwoSkiesOfOneLuminanceLightTheCrestsAlike)
{
    const ColorLinear warmSky{90.0f, 60.0f, 40.0f};
    const float luminance = ColorUtils::LinearRec709Luminance(warmSky);
    const ColorLinear graySky{luminance, luminance, luminance};
    const std::vector<Row> light = Run({{kSubsurface, kBase, kSunHue, kSunGain, warmSky, 0.4f, kNoonSun, 1.0f},
                                        {kSubsurface, kBase, kSunHue, kSunGain, graySky, 0.4f, kNoonSun, 1.0f}});
    const auto expectChannel = [](const char* channel, float warm, float gray)
    {
        SCOPED_TRACE(::testing::Message() << "channel=" << channel);
        EXPECT_NEAR(warm, gray, 1.0e-4f * gray);
    };
    expectChannel("r", light[0].X, light[1].X);
    expectChannel("g", light[0].Y, light[1].Y);
    expectChannel("b", light[0].Z, light[1].Z);
}

// The share toward the sun is the direct light as the radiance of a white diffuse surface (its luminance over pi), in
// the subsurface color and half in the sun's hue: channel by channel.
TEST_F(WaterCrestSubsurfaceShaderTest, TheShareTowardTheSunIsTheDirectLightInTheSubsurfaceColorAndHalfInTheSunsHue)
{
    const float sunLobe = 0.4f;
    const std::vector<Row> light = Run({{kSubsurface, 0.0f, kSunHue, kSunGain, kNoonSky, sunLobe, kNoonSun, 1.0f}});
    const float directLight = ColorUtils::LinearRec709Luminance(kNoonSun) / kPi;
    const auto expectChannel = [directLight, sunLobe](const char* channel, float crestLight, float color, float sun)
    {
        SCOPED_TRACE(::testing::Message() << "channel=" << channel);
        const float expected = kSunGain * sunLobe * color * (0.5f + 0.5f * sun) * directLight;
        EXPECT_NEAR(crestLight, expected, 1.0e-4f * expected);
    };
    expectChannel("r", light[0].X, kSubsurface.r, kSunHue.r);
    expectChannel("g", light[0].Y, kSubsurface.g, kSunHue.g);
    expectChannel("b", light[0].Z, kSubsurface.b, kSunHue.b);
}
