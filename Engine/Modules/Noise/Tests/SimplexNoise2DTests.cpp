// SimplexNoise2D against reference values of the vector form of the same noise (the form of the grass
// shader, `grass_wind.glsl` snoise), computed in double precision. The float noise is within 2e-5 of
// each one, so the scalar form here is the same field.

#include "Noise/Gradient/SimplexNoise2D.h"

#include <gtest/gtest.h>

namespace
{

struct ReferenceSample
{
    float X;
    float Y;
    double Value;
};

constexpr ReferenceSample kReference[] = {
    {0.0f, 0.0f, 0.0},
    {0.37f, -1.25f, -0.4343881629380074},
    {3.7f, 2.2f, 0.6911837682154258},
    {-12.5f, 40.25f, 0.6033440513983112},
    {101.3f, -77.9f, -0.4000606772894119},
    {0.5f, 0.5f, -0.47133295421789617},
    {250.75f, -3.125f, 0.7151538603068821},
};

} // namespace

TEST(SimplexNoise2D, MatchesTheReferenceValuesOfTheVectorForm)
{
    for (const ReferenceSample& sample : kReference)
    {
        EXPECT_NEAR(GameEngine::Noise::SimplexNoise2D(sample.X, sample.Y), sample.Value, 2.0e-5)
            << "at (" << sample.X << ", " << sample.Y << ")";
    }
}
