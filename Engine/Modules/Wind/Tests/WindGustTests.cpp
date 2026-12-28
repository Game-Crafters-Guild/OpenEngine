// The gust function: the shader's block (lifted out of wind_gust.glsl at build time) equals the C++ at
// sampled points, and a turn of the wind moves no gust.

#include "GlslShim.h"

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Noise/Gradient/SimplexNoise2D.h"
#include "Wind/WindQuery.h"
#include "WindGust.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>

namespace Shader
{
using namespace GameEngine::GlslShim;
using GameEngine::GlslShim::abs;
using GameEngine::GlslShim::floor;
using GameEngine::GlslShim::max;
#include "WindGustExtracted.h"
} // namespace Shader

using namespace GameEngine;

namespace
{

// Ground points in gust sizes: near the origin, across lattice cells and far out on both signs.
const Mathematics::Vector2 kSamplePoints[] = {
    {0.0f, 0.0f}, {0.37f, -1.25f}, {3.7f, 2.2f}, {-12.5f, 40.25f}, {101.3f, -77.9f}, {640.5f, 1210.25f},
};
const Mathematics::Vector2 kSampleTravels[] = {{0.0f, 0.0f}, {1.5f, -0.75f}, {-48.25f, 300.5f}};
constexpr float kSampleSeeds[] = {0.0f, 3.0f, -7.5f};

} // namespace

TEST(WindGust, ShaderBlockEqualsTheCppAtSampledPoints)
{
    for (const auto& point : kSamplePoints)
    {
        EXPECT_NEAR(Shader::WindSimplexNoise2D(Shader::vec2(point.x, point.y)),
                    Noise::SimplexNoise2D(point.x, point.y), 1.0e-6f)
            << "noise at (" << point.x << ", " << point.y << ")";
        for (const auto& travel : kSampleTravels)
        {
            for (float seed : kSampleSeeds)
            {
                const float shader = Shader::WindGustStrength(Shader::vec2(point.x, point.y),
                                                              Shader::vec2(travel.x, travel.y), seed);
                const float cpu = Wind::WindGustStrength(point, travel, seed);
                const float normalized = std::clamp((cpu - Wind::kMeanStrength) / Wind::kStrengthHalfRange, -1.0f, 1.0f);
                EXPECT_NEAR(Shader::WindGustFactor(shader, 0.7f), 1.0f + 0.7f * normalized, 5.0e-6f);
                EXPECT_NEAR(shader, cpu, 1.0e-6f) << "at (" << point.x << ", " << point.y << "), travel ("
                                                  << travel.x << ", " << travel.y << "), seed " << seed;
            }
        }
    }
}

// The gust at a point depends on the air's travel, never on the direction the wind blows now: a wind
// that turns keeps every gust where it is, and only the steady wind turns.
TEST(WindGust, ATurnOfTheWindMovesNoGust)
{
    const Mathematics::Vector3F64 travel(1234.5, 0.0, -987.25);
    const Wind::WindSettings before{.BlowsTowardDegrees = 30.0f, .SpeedMetersPerSecond = 8.0f, .Gustiness = 0.35f};
    Wind::WindSettings after = before;
    after.BlowsTowardDegrees = 210.0f;
    const Wind::WindQuery queryBefore(before, Wind::WindFrame(), travel);
    const Wind::WindQuery queryAfter(after, Wind::WindFrame(), travel);

    for (const auto& point : kSamplePoints)
    {
        const Mathematics::WorldPosition position{point.x * 70.0, 2.0, point.y * 70.0};
        const float32 factorBefore =
            queryBefore.SampleNow(position).Length() / queryBefore.SampleMean(position).Velocity.Length();
        const float32 factorAfter =
            queryAfter.SampleNow(position).Length() / queryAfter.SampleMean(position).Velocity.Length();
        EXPECT_NEAR(factorBefore, factorAfter, 1.0e-5f) << "at (" << position.X << ", " << position.Z << ")";
    }
}
