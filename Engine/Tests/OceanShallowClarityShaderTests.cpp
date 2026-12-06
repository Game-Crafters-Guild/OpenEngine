#include "OceanParamsProbeTest.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iterator>
#include <vector>

using namespace GameEngine::Ocean;

namespace
{
constexpr uint32_t kPathCount = 8;

// View-ray path lengths (m) through the water: the surface, inside the default
// window, its end, and well past it.
constexpr std::array<float, kPathCount> kPaths{0.0f, 0.5f, 1.0f, 2.0f, 3.5f, 6.0f, 8.0f, 20.0f};

// The probe's output block (ocean_shallow_clarity_probe.comp), std430.
struct ProbeResult
{
    float Scale[kPathCount];
    float Legacy[kPathCount];
    float SeenFromBelow;
    float Neighbours[3];
};

struct ProbeInput
{
    float Paths[kPathCount];
    float UnderBelow[2];
};

float Smoothstep(float edge0, float edge1, float x)
{
    const float t = std::fmin(std::fmax((x - edge0) / (edge1 - edge0), 0.0f), 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

class OceanShallowClarityShaderTest : public OceanParamsProbeTest
{
  protected:
    void SetUp() override { SetUpProbe("ocean_shallow_clarity_probe"); }

    // Uploads the real CPU parameter block, dispatches the probe once and reads
    // its result back.
    ProbeResult Run(const OceanParamsGPU& params, float underBelow)
    {
        ProbeInput input{};
        std::memcpy(input.Paths, kPaths.data(), sizeof(input.Paths));
        input.UnderBelow[0] = underBelow;
        input.UnderBelow[1] = 1.0f;
        ProbeResult result{};
        std::fill(std::begin(result.Scale), std::end(result.Scale), -17.0f);
        std::fill(std::begin(result.Legacy), std::end(result.Legacy), -17.0f);
        Dispatch(&params, &input, sizeof(input), &result, sizeof(result));
        return result;
    }
};
} // namespace

// The surface passes underBelow as 0 (above water) or 1 (seen from below).
// Above water the default upload must render exactly as the window's literals
// did: same bits at every path, not merely close. Seen from below there is no
// window, so the scale is exactly 1; it is not compared with the literal form
// there, whose nested mix a driver may contract to one ULP below 1.
TEST_F(OceanShallowClarityShaderTest, DefaultWindowMatchesTheFormerConstantsAboveWaterAndIsOneFromBelow)
{
    OceanParamsGPU params{};
    ASSERT_FLOAT_EQ(params.ShallowClarityDistance, 8.0f);
    ASSERT_FLOAT_EQ(params.ShallowClarityFloor, 0.22f);
    const ProbeResult above = Run(params, 0.0f);
    const ProbeResult below = Run(params, 1.0f);
    for (uint32_t i = 0; i < kPathCount; ++i)
    {
        SCOPED_TRACE(::testing::Message() << "path=" << kPaths[i]);
        uint32_t scaleBits = 0, legacyBits = 0;
        std::memcpy(&scaleBits, &above.Scale[i], sizeof(float));
        std::memcpy(&legacyBits, &above.Legacy[i], sizeof(float));
        EXPECT_EQ(scaleBits, legacyBits) << above.Scale[i] << " vs " << above.Legacy[i];
        EXPECT_EQ(below.Scale[i], 1.0f);
    }
}

// An authored window reaches the shader: the ramp ends at the authored distance
// and starts at the authored floor, and seen from below there is no window.
TEST_F(OceanShallowClarityShaderTest, AuthoredWindowReachesTheShader)
{
    struct Case
    {
        float Distance;
        float Floor;
    };
    for (const Case window : {Case{2.0f, 0.0f}, Case{3.5f, 0.6f}, Case{8.0f, 1.0f}, Case{20.0f, 0.22f}})
    {
        SCOPED_TRACE(::testing::Message() << "distance=" << window.Distance << " floor=" << window.Floor);
        OceanParamsGPU params{};
        params.ShallowClarityDistance = window.Distance;
        params.ShallowClarityFloor = window.Floor;
        // Neighbours on either side of the window's two floats.
        params.RefractionAvailable = 1u;
        params.RefractionDepthMatched = 1u;
        params.RefractionStrength = 0.35f;
        params.DepthFogStartDistance = 1.25f;
        const ProbeResult result = Run(params, 0.0f);
        for (uint32_t i = 0; i < kPathCount; ++i)
        {
            SCOPED_TRACE(::testing::Message() << "path=" << kPaths[i]);
            const float ramp = Smoothstep(0.0f, window.Distance, kPaths[i]);
            const float expected = window.Floor + (1.0f - window.Floor) * ramp;
            EXPECT_NEAR(result.Scale[i], expected, 1.0e-5f);
        }
        EXPECT_FLOAT_EQ(result.Scale[0], window.Floor);
        EXPECT_FLOAT_EQ(result.SeenFromBelow, 1.0f);
        EXPECT_FLOAT_EQ(result.Neighbours[0], 3.0f);
        EXPECT_FLOAT_EQ(result.Neighbours[1], 0.35f);
        EXPECT_FLOAT_EQ(result.Neighbours[2], 1.25f);
    }
}
