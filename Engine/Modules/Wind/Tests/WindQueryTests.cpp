// The query: the defaults, the direction convention, the layers by height, the gust band and its mean,
// and the wind on a planet's surface.

#include "Mathematics/Vector3.h"
#include "Wind/WindQuery.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr Wind::WindSettings kBreeze{.BlowsTowardDegrees = 30.0f, .SpeedMetersPerSecond = 8.0f, .Gustiness = 0.35f};

void ExpectVectorNear(const Mathematics::Vector3& actual, const Mathematics::Vector3& expected, float tolerance)
{
    EXPECT_NEAR(actual.x, expected.x, tolerance);
    EXPECT_NEAR(actual.y, expected.y, tolerance);
    EXPECT_NEAR(actual.z, expected.z, tolerance);
}

// Meters per second toward `degrees` on a flat world: 0 is +X, 90 is +Z.
Mathematics::Vector3 FlatWind(float degrees, float speed)
{
    const float radians = degrees * std::numbers::pi_v<float> / 180.0f;
    return {std::cos(radians) * speed, 0.0f, std::sin(radians) * speed};
}

// The factor of the wind now over the steady wind on a 40 x 40 grid of ground points 17 m apart
// (680 m a side), each checked to lie along the steady wind.
std::vector<float> NowOverSteadyOnAGrid(const Wind::WindQuery& query)
{
    std::vector<float> factors;
    for (int x = 0; x < 40; ++x)
    {
        for (int z = 0; z < 40; ++z)
        {
            const Mathematics::WorldPosition point{x * 17.0, 1.0, z * 17.0};
            const Mathematics::Vector3 mean = query.SampleMean(point).Velocity;
            const Mathematics::Vector3 now = query.SampleNow(point);
            const float factor = Mathematics::Vector3::Dot(now, mean) / mean.LengthSquared();
            ExpectVectorNear(now, mean * factor, 1.0e-4f);
            factors.push_back(factor);
        }
    }
    return factors;
}

} // namespace

TEST(WindQuery, AUniformProfileKeepsItsHeadingAndSpeed)
{
    const Wind::WindQuery query(kBreeze, {}, {});
    const auto mean = query.SampleMean({-5.0e4, 900.0, 1.0e5});
    ExpectVectorNear(mean.Velocity, FlatWind(30.0f, 8.0f), 1.0e-5f);
    EXPECT_FLOAT_EQ(mean.Gustiness, 0.35f);
}

TEST(WindQuery, AnEmptyProfileIsCalmAtEveryHeight)
{
    const Wind::WindQuery query;
    for (const Mathematics::WorldPosition& point :
         {Mathematics::WorldPosition{}, Mathematics::WorldPosition{-5.0e4, 900.0, 1.0e5}})
    {
        const Wind::WindSample mean = query.SampleMean(point);
        ExpectVectorNear(mean.Velocity, {}, 0.0f);
        EXPECT_FLOAT_EQ(mean.Gustiness, 0.0f);
    }
}

// The wind at height 0 toward +X at 4 m/s, a layer toward +Z at 10 m/s at 100 m and one toward -X at 20 m/s at
// 50 m, given out of order: between two heights the wind is their blend, above the top it is the top's.
TEST(WindQuery, TheLayersBlendByHeightInOrderOfHeight)
{
    Wind::WindSettings settings;
    settings.BlowsTowardDegrees = 0.0f;
    settings.SpeedMetersPerSecond = 4.0f;
    settings.Layers[0] = {100.0f, 90.0f, 10.0f};
    settings.Layers[1] = {50.0f, 180.0f, 20.0f};
    settings.LayerCount = 2;
    const Wind::WindQuery query(settings, Wind::WindFrame(), {});

    ExpectVectorNear(query.SampleMean({0.0, -10.0, 0.0}).Velocity, {4.0f, 0.0f, 0.0f}, 1.0e-4f);
    ExpectVectorNear(query.SampleMean({0.0, 25.0, 0.0}).Velocity, {-8.0f, 0.0f, 0.0f}, 1.0e-4f);
    ExpectVectorNear(query.SampleMean({0.0, 75.0, 0.0}).Velocity, {-10.0f, 0.0f, 5.0f}, 1.0e-4f);
    ExpectVectorNear(query.SampleMean({0.0, 4000.0, 0.0}).Velocity, {0.0f, 0.0f, 10.0f}, 1.0e-4f);
}

// A layer below height 0 sets the wind at its height: below it the layer holds, and up to 0 the wind
// blends to the fields of the settings.
TEST(WindQuery, ALayerBelowHeightZeroHoldsBelowIt)
{
    Wind::WindSettings settings;
    settings.BlowsTowardDegrees = 0.0f;
    settings.SpeedMetersPerSecond = 4.0f;
    settings.Layers[0] = {-50.0f, 180.0f, 20.0f};
    settings.LayerCount = 1;
    const Wind::WindQuery query(settings, Wind::WindFrame(), {});

    ExpectVectorNear(query.SampleMean({0.0, -100.0, 0.0}).Velocity, {-20.0f, 0.0f, 0.0f}, 1.0e-4f);
    ExpectVectorNear(query.SampleMean({0.0, -25.0, 0.0}).Velocity, {-8.0f, 0.0f, 0.0f}, 1.0e-4f);
    ExpectVectorNear(query.SampleMean({0.0, 10.0, 0.0}).Velocity, {4.0f, 0.0f, 0.0f}, 1.0e-4f);
}

// A layer at height 0 holds at 0 and above, with or without a layer below 0. Below 0 the wind is the
// one the lower neighbor gives: the settings' own fields, or their blend with the layer below.
TEST(WindQuery, ALayerAtHeightZeroHoldsAtZeroAndAbove)
{
    Wind::WindSettings settings;
    settings.BlowsTowardDegrees = 0.0f;
    settings.SpeedMetersPerSecond = 4.0f;
    settings.Layers[0] = {0.0f, 90.0f, 10.0f};
    settings.LayerCount = 1;
    const Wind::WindQuery alone(settings, Wind::WindFrame(), {});
    ExpectVectorNear(alone.SampleMean({0.0, 0.0, 0.0}).Velocity, {0.0f, 0.0f, 10.0f}, 1.0e-4f);
    ExpectVectorNear(alone.SampleMean({0.0, 10.0, 0.0}).Velocity, {0.0f, 0.0f, 10.0f}, 1.0e-4f);
    ExpectVectorNear(alone.SampleMean({0.0, -10.0, 0.0}).Velocity, {4.0f, 0.0f, 0.0f}, 1.0e-4f);

    settings.Layers[1] = {-50.0f, 180.0f, 20.0f};
    settings.LayerCount = 2;
    const Wind::WindQuery withLayerBelow(settings, Wind::WindFrame(), {});
    ExpectVectorNear(withLayerBelow.SampleMean({0.0, 0.0, 0.0}).Velocity, {0.0f, 0.0f, 10.0f}, 1.0e-4f);
    ExpectVectorNear(withLayerBelow.SampleMean({0.0, 10.0, 0.0}).Velocity, {0.0f, 0.0f, 10.0f}, 1.0e-4f);
    ExpectVectorNear(withLayerBelow.SampleMean({0.0, -10.0, 0.0}).Velocity, {-0.8f, 0.0f, 0.0f}, 1.0e-4f);
}

// The wind now rises and falls about the steady wind along its direction, inside 1 -/+ Gustiness of it.
TEST(WindQuery, TheWindNowStaysInTheGustinessBandAlongTheSteadyWind)
{
    const Wind::WindQuery query(kBreeze, Wind::WindFrame(), {350.0, 0.0, -120.0});
    const float gustiness = query.Settings().Gustiness;
    for (const float factor : NowOverSteadyOnAGrid(query))
    {
        EXPECT_GE(factor, 1.0f - gustiness - 1.0e-5f);
        EXPECT_LE(factor, 1.0f + gustiness + 1.0e-5f);
    }
}

// Over 680 m of ground the wind now averages the steady wind, so SampleMean is the mean of SampleNow,
// and its gusts reach both ends of the Gustiness band.
TEST(WindQuery, TheWindNowAveragesTheSteadyWindAndReachesBothEndsOfTheBand)
{
    const Wind::WindQuery query(kBreeze, Wind::WindFrame(), {350.0, 0.0, -120.0});
    const float gustiness = query.Settings().Gustiness;
    const std::vector<float> factors = NowOverSteadyOnAGrid(query);
    float sum = 0.0f;
    for (const float factor : factors)
        sum += factor;
    EXPECT_NEAR(sum / static_cast<float>(factors.size()), 1.0f, 0.02f);
    EXPECT_NEAR(*std::min_element(factors.begin(), factors.end()), 1.0f - gustiness, 0.05f);
    EXPECT_NEAR(*std::max_element(factors.begin(), factors.end()), 1.0f + gustiness, 0.05f);
}

// On a planet the wind lies in the surface: on the equator a wind toward 90 degrees blows toward the
// pole along the axis, and at a pole there is no wind.
TEST(WindQuery, OnAPlanetTheWindFollowsTheSurfaceAndIsStillAtThePoles)
{
    Wind::WindSettings settings;
    settings.BlowsTowardDegrees = 90.0f;
    settings.SpeedMetersPerSecond = 6.0f;
    const Mathematics::WorldPosition center{0.0, -5000.0, 0.0};
    const Wind::WindQuery query(settings, Wind::WindFrame::Planet(center, 5000.0), {});

    ExpectVectorNear(query.SampleMean({5010.0, -5000.0, 0.0}).Velocity, {0.0f, 6.0f, 0.0f}, 1.0e-4f);
    ExpectVectorNear(query.SampleMean({0.0, 0.0, 0.0}).Velocity, {0.0f, 0.0f, 0.0f}, 0.0f);
    ExpectVectorNear(query.SampleNow({0.0, -10000.0, 0.0}), {0.0f, 0.0f, 0.0f}, 0.0f);
}

TEST(WindQuery, VerticalWindHasNoDirectionAtThePlanetCenter)
{
    Wind::WindSettings settings{};
    settings.SpeedMetersPerSecond = 0.0f;
    settings.VerticalSpeed = 4.0f;
    const Wind::WindQuery query(settings, Wind::WindFrame::Planet({}, 5000.0), {});
    ExpectVectorNear(query.SampleMean({}).Velocity, {}, 0.0f);
    ExpectVectorNear(query.SampleMean({5000.0, 0.0, 0.0}).Velocity, {4.0f, 0.0f, 0.0f}, 1e-5f);
}

TEST(WindQuery, SampleMeanAtHeightMatchesSampleMeanInLocalAxes)
{
    Wind::WindSettings settings{};
    settings.BlowsTowardDegrees = 15.0f;
    settings.SpeedMetersPerSecond = 8.3f;
    settings.VerticalSpeed = 1.5f;
    settings.Gustiness = 0.45f;
    settings.Layers[0] = {-50.0f, 200.0f, 6.0f, -0.5f};
    settings.Layers[1] = {100.0f, 125.0f, 19.1f, 0.25f};
    settings.Layers[2] = {300.0f, 270.0f, 12.0f, 0.0f};
    settings.LayerCount = 3;

    const Wind::WindQuery flatQuery(settings, Wind::WindFrame(), {});
    for (const float height : {-100.0f, -50.0f, -25.0f, 0.0f, 50.0f, 100.0f, 200.0f, 300.0f, 500.0f})
    {
        const Wind::WindSample atHeight = flatQuery.SampleMeanAtHeight(height);
        const Wind::WindSample atPoint = flatQuery.SampleMean({0.0, static_cast<double>(height), 0.0});
        ExpectVectorNear(atHeight.Velocity, atPoint.Velocity, 1.0e-5f);
        EXPECT_FLOAT_EQ(atHeight.Gustiness, atPoint.Gustiness);
    }

    // On a planet, SampleMeanAtHeight still reports local East / Up / North independent of poles.
    const Wind::WindQuery planetQuery(settings, Wind::WindFrame::Planet({0.0, -5000.0, 0.0}, 5000.0), {});
    const Wind::WindSample highLocal = planetQuery.SampleMeanAtHeight(100.0f);
    ExpectVectorNear(highLocal.Velocity, {FlatWind(125.0f, 19.1f).x, 0.25f, FlatWind(125.0f, 19.1f).z}, 1.0e-4f);
    EXPECT_FLOAT_EQ(highLocal.Gustiness, 0.45f);

    // NaN height clamps to the lowest layer safely.
    const Wind::WindSample nanSample = flatQuery.SampleMeanAtHeight(std::numeric_limits<float>::quiet_NaN());
    ExpectVectorNear(nanSample.Velocity, flatQuery.SampleMeanAtHeight(-50.0f).Velocity, 1.0e-5f);
}
