#include <gtest/gtest.h>

#include "CBTTerrain/CBTPlanetShading.h"
#include "GlslShim.h"
#include "Types/Fnv1a.h"

namespace GameEngine::GlslShim
{
namespace
{
// The shader and CPU twin use the same PCG permutation. Count the calls in the
// shipped cell, since repeating a hash gives exactly the same color.
uint g_HashCalls = 0;

uint GE_HashU32(uint key)
{
    ++g_HashCalls;
    return Hashing::PcgHash32(key);
}

float GE_HashUnit(uint key)
{
    ++g_HashCalls;
    return Hashing::PcgHashUnit(key);
}

#include "CBTVariationCellExtracted.h"

TEST(CBTVariationCell, SharesCornerHashesAndMatchesTheCpuReference)
{
    // Cross zero in each axis. Fractions are exact binary values even at the outer cells.
    for (int x : {-8192, -1, 0, 634})
    {
        for (int y : {-1, 0, 177})
        {
            for (int z : {-134, -1, 0})
            {
                for (float t : {0.0f, 0.25f, 0.5f, 0.75f})
                {
                    const vec3 f(t, 0.5f, 0.75f - t);
                    const vec3 weights = f * f * (3.0f - 2.0f * f);
                    g_HashCalls = 0;
                    const float actual =
                        CBT_VariationCell(static_cast<uint>(x), static_cast<uint>(y), static_cast<uint>(z), weights);
                    ASSERT_EQ(g_HashCalls, 2u + 4u + 8u);
                    const float expected = CBTTerrain::VariationValueNoise(
                        static_cast<float>(x) + f.x, static_cast<float>(y) + f.y, static_cast<float>(z) + f.z);
                    EXPECT_NEAR(actual, expected, 1e-6f);
                }
            }
        }
    }
}
} // namespace
} // namespace GameEngine::GlslShim
