// InterleavedGradientNoise against a table of its values. The values are the float32 steps of the shader's
// expression (GE_InterleavedGradientNoise, interleaved_gradient_noise.glsl) with its constants, each rounded to
// float32. A change of a constant or of the order of the steps changes a value here.

#include "Mathematics/Vector2.h"
#include "Noise/InterleavedGradientNoise.h"

#include <gtest/gtest.h>

namespace
{

struct PinnedSample
{
    GameEngine::Mathematics::Vector2 Pixel;
    float Value;
};

const PinnedSample kPinned[] = {
    {{0.5f, 0.5f}, 0.932491302f},
    {{1.5f, 0.5f}, 0.488204002f},
    {{0.5f, 1.5f}, 0.241760492f},
    {{7.5f, 3.5f}, 0.750293732f},
    {{63.5f, 63.5f}, 0.494701385f},
    {{1919.5f, 1079.5f}, 0.354457378f},
    {{4095.5f, 2047.5f}, 0.537677765f},
    {{10.25f, 20.75f}, 0.863399506f},
};

} // namespace

TEST(InterleavedGradientNoiseTests, KeepsTheValuesOfTheShaderNoise)
{
    for (const PinnedSample& sample : kPinned)
        EXPECT_EQ(GameEngine::Noise::InterleavedGradientNoise(sample.Pixel), sample.Value)
            << "pixel (" << sample.Pixel.x << ", " << sample.Pixel.y << ")";
}

TEST(InterleavedGradientNoiseTests, ValuesStayInTheUnitIntervalAndSpreadEvenly)
{
    constexpr int kSide = 64;
    constexpr int kBinCount = 8;
    int bins[kBinCount] = {};
    for (int y = 0; y < kSide; ++y)
    {
        for (int x = 0; x < kSide; ++x)
        {
            const float value =
                GameEngine::Noise::InterleavedGradientNoise({static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f});
            ASSERT_GE(value, 0.0f);
            ASSERT_LT(value, 1.0f);
            ++bins[static_cast<int>(value * kBinCount)];
        }
    }
    // An even spread puts 512 of the 4096 pixels in each eighth; the noise keeps each bin within 10 percent of it.
    constexpr int kExpected = kSide * kSide / kBinCount;
    for (int bin = 0; bin < kBinCount; ++bin)
        EXPECT_NEAR(bins[bin], kExpected, kExpected / 10) << "bin " << bin;
}
