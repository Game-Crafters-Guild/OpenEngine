#include "OceanParamsProbeTest.h"

#include "Types/Color.h"
#include "Types/ColorUtils.h"

#include <gtest/gtest.h>

#include <vector>

namespace
{
using GameEngine::ColorLinear;
namespace ColorUtils = GameEngine::ColorUtils;

// One row of the probe (water_underside_glow_probe.comp), std430 vec4.
struct Row
{
    float X, Y, Z, W;
};

// One case of the probe: the shallow tint, how far the point faces the refracted sun (0..1), the sun's hue and
// the sky's light on the water.
struct GlowCase
{
    ColorLinear ShallowTint;
    float Window;
    ColorLinear SunHue;
    ColorLinear SkyLight;
};

constexpr ColorLinear kShallowTint{0.42f, 0.75f, 0.69f};
constexpr ColorLinear kSunHue{1.0f, 0.95f, 0.9f};
// The sky's light on the sea at a clear noon and under a full moon, in the engine's unitless radiance: lights in lux
// arrive divided by the reference white, so a day is about 400,000 times a night.
constexpr ColorLinear kNoonSky{52.0f, 64.0f, 81.0f};
constexpr ColorLinear kMoonSky{0.00013f, 0.00016f, 0.0002f};

ColorLinear ColorOf(const Row& row)
{
    return ColorLinear(row.X, row.Y, row.Z);
}

class WaterUndersideGlowShaderTest : public OceanParamsProbeTest
{
  protected:
    void SetUp() override { SetUpProbe("water_underside_glow_probe"); }

    // The glow of every case. The probe binds no parameter block.
    std::vector<Row> Run(const std::vector<GlowCase>& cases)
    {
        std::vector<Row> input;
        for (const GlowCase& c : cases)
        {
            input.push_back({c.ShallowTint.r, c.ShallowTint.g, c.ShallowTint.b, c.Window});
            input.push_back({c.SunHue.r, c.SunHue.g, c.SunHue.b, 0.0f});
            input.push_back({c.SkyLight.r, c.SkyLight.g, c.SkyLight.b, 0.0f});
        }
        std::vector<Row> result(cases.size(), Row{-17.0f, -17.0f, -17.0f, -17.0f});
        Dispatch(nullptr, input.data(), input.size() * sizeof(Row), result.data(), result.size() * sizeof(Row));
        return result;
    }
};
} // namespace

// The underside shows the sky's light through the water: with no light on the sea it gives none, away from the
// refracted sun and toward it.
TEST_F(WaterUndersideGlowShaderTest, ASeaWithNoLightOnItGlowsNotFromBelow)
{
    const ColorLinear dark{0.0f, 0.0f, 0.0f};
    const std::vector<Row> glow = Run({{kShallowTint, 0.0f, kSunHue, dark}, {kShallowTint, 1.0f, kSunHue, dark}});
    for (const Row& row : glow)
    {
        EXPECT_EQ(row.X, 0.0f);
        EXPECT_EQ(row.Y, 0.0f);
        EXPECT_EQ(row.Z, 0.0f);
    }
}

// The glow is as much of the sky's light at midnight as at noon: under a moon it is no brighter than the light that
// falls on the sea, where a fixed radiance would be a thousand times that light.
TEST_F(WaterUndersideGlowShaderTest, TheGlowIsTheSameShareOfTheSkysLightByDayAndByNight)
{
    for (const float window : {0.0f, 0.4f, 1.0f})
    {
        SCOPED_TRACE(::testing::Message() << "window=" << window);
        const std::vector<Row> glow =
            Run({{kShallowTint, window, kSunHue, kNoonSky}, {kShallowTint, window, kSunHue, kMoonSky}});
        const float noonSky = ColorUtils::LinearRec709Luminance(kNoonSky);
        const float moonSky = ColorUtils::LinearRec709Luminance(kMoonSky);
        const float noonShare = ColorUtils::LinearRec709Luminance(ColorOf(glow[0])) / noonSky;
        const float moonShare = ColorUtils::LinearRec709Luminance(ColorOf(glow[1])) / moonSky;
        EXPECT_GT(noonShare, 0.1f);
        EXPECT_NEAR(moonShare, noonShare, 0.01f * noonShare);
        EXPECT_LE(ColorUtils::LinearRec709Luminance(ColorOf(glow[1])), 2.0f * moonSky);
    }
}

// Away from the refracted sun the glow is 0.35 of the shallow tint in the sky's light, channel by channel; toward it,
// the whole tint, and the sun's hue at half the sky's luminance.
TEST_F(WaterUndersideGlowShaderTest, TheGlowIsTheShallowTintInTheSkysLightAndTheSunsHueTowardTheSun)
{
    const std::vector<Row> glow =
        Run({{kShallowTint, 0.0f, kSunHue, kNoonSky}, {kShallowTint, 1.0f, kSunHue, kNoonSky}});
    const float skyLight = ColorUtils::LinearRec709Luminance(kNoonSky);
    const ColorLinear away = ColorOf(glow[0]);
    const ColorLinear toward = ColorOf(glow[1]);
    const auto expectChannel = [skyLight](const char* channel, float awayGlow, float towardGlow, float tint, float sky,
                                          float sun)
    {
        SCOPED_TRACE(::testing::Message() << "channel=" << channel);
        const float lit = tint * sky;
        EXPECT_NEAR(awayGlow, 0.35f * lit, 1.0e-4f * lit);
        EXPECT_NEAR(towardGlow, lit + 0.5f * sun * skyLight, 1.0e-4f * (lit + skyLight));
    };
    expectChannel("r", away.r, toward.r, kShallowTint.r, kNoonSky.r, kSunHue.r);
    expectChannel("g", away.g, toward.g, kShallowTint.g, kNoonSky.g, kSunHue.g);
    expectChannel("b", away.b, toward.b, kShallowTint.b, kNoonSky.b, kSunHue.b);
}
