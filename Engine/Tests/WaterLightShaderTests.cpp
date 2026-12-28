// The light that comes down through the water above a point (Includes/water_light.glsl), through
// water_light_probe.comp: the sun's share along its refracted way, the sky's share along the mean way of its rays, and
// the water that a dry box takes off the way.
#include "OceanParamsProbeTest.h"

#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Vector3.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <numbers>
#include <vector>

namespace
{
using GameEngine::Engine::Renderer::WaterLight;
using GameEngine::Mathematics::Vector3;

constexpr double kWaterIndex = 1.333;
// Red goes within a few meters, green and blue reach far down.
const Vector3 kSeaAttenuation{0.30f, 0.05f, 0.03f};

// One row of the probe, std430 vec4.
struct Row
{
    float X, Y, Z, W;
};

struct LightCase
{
    WaterLight Water;
    Vector3 Point;
    float TowardLightUp = 1.0f;
};

struct LightResult
{
    Vector3 Sun;
    Vector3 Sky;
    float Depth;
};

WaterLight SeaAtZero()
{
    WaterLight water{};
    water.AttenuationPerMeter = kSeaAttenuation;
    return water;
}

// The cosine of a ray under a flat surface that came down with the cosine `above` (Snell's law).
double RefractedCosine(double above)
{
    const double sine = std::sqrt(1.0 - above * above) / kWaterIndex;
    return std::sqrt(1.0 - sine * sine);
}

// The unpolarized light that passes the surface at the cosine `above` (Fresnel's equations).
double SurfaceTransmittance(double above)
{
    const double below = RefractedCosine(above);
    const double s = (above - kWaterIndex * below) / (above + kWaterIndex * below);
    const double p = (below - kWaterIndex * above) / (below + kWaterIndex * above);
    return 1.0 - 0.5 * (s * s + p * p);
}

// The mean cosine under the surface of an overcast sky's light, whose radiance is (1 + 2 cos) / 3 of the zenith's: the
// light that falls on a level plane over the light that passes a point.
double OvercastMeanCosine()
{
    constexpr int kRings = 20000;
    double onPlane = 0.0;
    double throughPoint = 0.0;
    for (int ring = 0; ring < kRings; ++ring)
    {
        const double angle = (ring + 0.5) / kRings * 0.5 * std::numbers::pi;
        const double above = std::cos(angle);
        const double flux = (1.0 + 2.0 * above) / 3.0 * SurfaceTransmittance(above) * above * std::sin(angle);
        onPlane += flux;
        throughPoint += flux / RefractedCosine(above);
    }
    return onPlane / throughPoint;
}

// Each channel of `share` is the light left after `meters` of water.
void ExpectShareAfter(const Vector3& share, double meters, double tolerance)
{
    EXPECT_NEAR(share.x, std::exp(-kSeaAttenuation.x * meters), tolerance) << "red after " << meters << " m";
    EXPECT_NEAR(share.y, std::exp(-kSeaAttenuation.y * meters), tolerance) << "green after " << meters << " m";
    EXPECT_NEAR(share.z, std::exp(-kSeaAttenuation.z * meters), tolerance) << "blue after " << meters << " m";
}

void ExpectSame(const Vector3& actual, const Vector3& expected)
{
    EXPECT_EQ(actual.x, expected.x);
    EXPECT_EQ(actual.y, expected.y);
    EXPECT_EQ(actual.z, expected.z);
}

class WaterLightShaderTest : public OceanParamsProbeTest
{
  protected:
    void SetUp() override { SetUpProbe("water_light_probe"); }

    std::vector<LightResult> Run(const std::vector<LightCase>& cases)
    {
        std::vector<Row> input;
        for (const LightCase& c : cases)
        {
            const Vector3& a = c.Water.AttenuationPerMeter;
            input.push_back({a.x, a.y, a.z, c.Water.SurfaceY});
            input.push_back({c.Point.x, c.Point.y, c.Point.z, c.TowardLightUp});
            for (const WaterLight::DryBox& box : c.Water.DryBoxes)
                input.push_back({box.Min.x, box.Min.y, box.Min.z, 0.0f});
            for (const WaterLight::DryBox& box : c.Water.DryBoxes)
                input.push_back({box.Max.x, box.Max.y, box.Max.z, 0.0f});
        }
        std::vector<Row> rows(cases.size() * 2, Row{-17.0f, -17.0f, -17.0f, -17.0f});
        Dispatch(nullptr, input.data(), input.size() * sizeof(Row), rows.data(), rows.size() * sizeof(Row));
        std::vector<LightResult> results;
        for (size_t i = 0; i < rows.size(); i += 2)
            results.push_back({Vector3(rows[i].X, rows[i].Y, rows[i].Z),
                               Vector3(rows[i + 1].X, rows[i + 1].Y, rows[i + 1].Z), rows[i].W});
        return results;
    }
};
} // namespace

// A point over the surface, and one in water that takes nothing, have all of the light, to the bit.
TEST_F(WaterLightShaderTest, NoWaterTakesNoLight)
{
    WaterLight clear = SeaAtZero();
    clear.AttenuationPerMeter = Vector3{};
    const std::vector<LightResult> results = Run({{SeaAtZero(), Vector3(3.0f, 0.5f, -2.0f), 0.4f},
                                                  {SeaAtZero(), Vector3(3.0f, 0.0f, -2.0f), 0.4f},
                                                  {clear, Vector3(3.0f, -20.0f, -2.0f), 0.4f}});
    for (const LightResult& result : results)
    {
        ExpectSame(result.Sun, Vector3(1.0f, 1.0f, 1.0f));
        ExpectSame(result.Sky, Vector3(1.0f, 1.0f, 1.0f));
    }
}

// The light goes on without a step from the air into the water, so no line runs along a beach at the rest level.
TEST_F(WaterLightShaderTest, TheLightHasNoStepAtTheSurface)
{
    constexpr float kDepth = 0.001f;
    for (const float up : {1.0f, 0.0f})
    {
        const std::vector<LightResult> results = Run({{SeaAtZero(), Vector3(0.0f, kDepth, 0.0f), up},
                                                      {SeaAtZero(), Vector3(0.0f, -kDepth, 0.0f), up}});
        EXPECT_LT(results[1].Sun.x, 1.0f) << "a millimeter of water is water";
        EXPECT_NEAR(results[1].Sun.x, results[0].Sun.x, 2.0f * kDepth * kSeaAttenuation.x);
        EXPECT_NEAR(results[1].Sky.x, results[0].Sky.x, 2.0f * kDepth * kSeaAttenuation.x);
    }
}

// The sun's way through the water is the refracted one: the depth itself under a zenith sun, and no more than one and
// a half times the depth for a sun on the horizon.
TEST_F(WaterLightShaderTest, TheSunLosesLightAlongItsRefractedWay)
{
    constexpr float kDepth = 10.0f;
    for (const float elevation : {90.0f, 60.0f, 30.0f, 10.0f, 0.0f})
    {
        SCOPED_TRACE(::testing::Message() << "the sun " << elevation << " degrees up");
        const float up = std::sin(GameEngine::Mathematics::ToRadians(elevation));
        const LightResult result = Run({{SeaAtZero(), Vector3(0.0f, -kDepth, 0.0f), up}}).front();
        EXPECT_FLOAT_EQ(result.Depth, kDepth);
        ExpectShareAfter(result.Sun, kDepth / RefractedCosine(up), 1.0e-4);
        EXPECT_LT(kDepth / RefractedCosine(up), 1.52 * kDepth);
    }
}

// The sky's light comes from every side: its way is the depth over the mean cosine of an overcast sky's light under
// the surface, whatever the sun does.
TEST_F(WaterLightShaderTest, TheSkyLosesLightAlongTheMeanWayOfItsRays)
{
    const double meanCosine = OvercastMeanCosine();
    for (const float depth : {0.5f, 5.0f, 20.0f})
    {
        const std::vector<LightResult> results = Run({{SeaAtZero(), Vector3(0.0f, -depth, 0.0f), 1.0f},
                                                      {SeaAtZero(), Vector3(0.0f, -depth, 0.0f), 0.1f}});
        ExpectShareAfter(results[0].Sky, depth / meanCosine, 0.004);
        ExpectSame(results[0].Sky, results[1].Sky);
    }
}

// The air of a dry box is no water: a point in it has the light at the box's ceiling. A dock whose box reaches over the
// surface has all of the light, and a point beside or under a box has none of its air.
TEST_F(WaterLightShaderTest, ADryBoxTakesItsAirOffTheWay)
{
    WaterLight water = SeaAtZero();
    // A sunken room in the last box, 4 m high under 6 m of water, and an open dock in the first.
    water.DryBoxes[3] = {Vector3(100.0f, -10.0f, 100.0f), Vector3(108.0f, -6.0f, 108.0f)};
    water.DryBoxes[0] = {Vector3(-20.0f, -9.0f, -20.0f), Vector3(-10.0f, 2.0f, -10.0f)};
    const std::vector<LightResult> results = Run({{water, Vector3(104.0f, -9.5f, 104.0f)},
                                                  {water, Vector3(104.0f, -6.5f, 104.0f)},
                                                  {water, Vector3(-15.0f, -8.0f, -15.0f)},
                                                  {water, Vector3(99.0f, -9.5f, 104.0f)},
                                                  {water, Vector3(104.0f, -12.0f, 104.0f)},
                                                  // On the room's floor, on two of its walls and on its ceiling, where
                                                  // rounding may put a surface on either side of the face.
                                                  {water, Vector3(104.0f, -10.0f, 104.0f)},
                                                  {water, Vector3(104.0f, -10.001f, 104.0f)},
                                                  {water, Vector3(100.0f, -9.0f, 104.0f)},
                                                  {water, Vector3(104.0f, -9.0f, 108.001f)},
                                                  {water, Vector3(104.0f, -6.0f, 104.0f)},
                                                  // A box that is not set has no margin either: this point lies on it.
                                                  {water, Vector3(0.0f, -0.01f, 0.0f)}});
    const std::array<float, 11> depths{6.0f, 6.0f, 0.0f, 9.5f, 12.0f, 6.0f, 6.0f, 6.0f, 6.0f, 6.0f, 0.01f};
    for (size_t i = 0; i < depths.size(); ++i)
    {
        SCOPED_TRACE(::testing::Message() << "point " << i);
        EXPECT_FLOAT_EQ(results[i].Depth, depths[i]);
        ExpectShareAfter(results[i].Sun, depths[i], 1.0e-4);
    }
}
