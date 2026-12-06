// The query: the defaults, the direction convention, the layers by height, the gust band and its mean,
// and the wind on a planet's surface.

#include "Mathematics/Vector3.h"
#include "Wind/WindQuery.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <vector>

using namespace GameEngine;

namespace
{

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

TEST(WindQuery, TheDefaultIsEightMetersPerSecondTowardThirtyDegreesEverywhere)
{
    const Wind::WindQuery query;
    for (const Mathematics::WorldPosition& point :
         {Mathematics::WorldPosition{}, Mathematics::WorldPosition{-5.0e4, 900.0, 1.0e5}})
    {
        const Wind::WindSample mean = query.SampleMean(point);
        ExpectVectorNear(mean.Velocity, FlatWind(30.0f, 8.0f), 1.0e-5f);
        EXPECT_FLOAT_EQ(mean.Gustiness, 0.35f);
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
    const Wind::WindQuery query(Wind::WindSettings{}, Wind::WindFrame(), {350.0, 0.0, -120.0});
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
    const Wind::WindQuery query(Wind::WindSettings{}, Wind::WindFrame(), {350.0, 0.0, -120.0});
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
