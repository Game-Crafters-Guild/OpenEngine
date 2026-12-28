#include <gtest/gtest.h>

#include "Mathematics/Easing.h"
#include "Mathematics/Interpolation.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

using namespace GameEngine::Math;

// ---------------------------------------------------------------------------
// Lerp
// ---------------------------------------------------------------------------

TEST(MathInterpolation, LerpAtZero)
{
    EXPECT_FLOAT_EQ(Lerp(0.0f, 10.0f, 0.0f), 0.0f);
}

TEST(MathInterpolation, LerpAtOne)
{
    EXPECT_FLOAT_EQ(Lerp(0.0f, 10.0f, 1.0f), 10.0f);
}

TEST(MathInterpolation, LerpAtHalf)
{
    EXPECT_FLOAT_EQ(Lerp(0.0f, 10.0f, 0.5f), 5.0f);
}

TEST(MathInterpolation, LerpNegativeValues)
{
    EXPECT_FLOAT_EQ(Lerp(-10.0f, 10.0f, 0.5f), 0.0f);
    EXPECT_FLOAT_EQ(Lerp(-20.0f, -10.0f, 0.5f), -15.0f);
}

// ---------------------------------------------------------------------------
// Clamp01
// ---------------------------------------------------------------------------

TEST(MathInterpolation, Clamp01BelowZero)
{
    EXPECT_FLOAT_EQ(Clamp01(-0.5f), 0.0f);
}

TEST(MathInterpolation, Clamp01AboveOne)
{
    EXPECT_FLOAT_EQ(Clamp01(1.5f), 1.0f);
}

TEST(MathInterpolation, Clamp01InRange)
{
    EXPECT_FLOAT_EQ(Clamp01(0.5f), 0.5f);
}

// ---------------------------------------------------------------------------
// MoveTowards
// ---------------------------------------------------------------------------

TEST(MathInterpolation, MoveTowardsReachesTheTargetWithinOneStep)
{
    EXPECT_EQ(MoveTowards(1.0f, 1.5f, 0.5f), 1.5f);
    EXPECT_EQ(MoveTowards(1.0f, 0.75f, 0.5f), 0.75f);
    EXPECT_EQ(MoveTowards(2.0f, 2.0f, 0.5f), 2.0f);
}

TEST(MathInterpolation, MoveTowardsMovesOneStepAndNeverPassesTheTarget)
{
    EXPECT_FLOAT_EQ(MoveTowards(0.0f, 10.0f, 3.0f), 3.0f);
    EXPECT_FLOAT_EQ(MoveTowards(0.0f, -10.0f, 3.0f), -3.0f);
    EXPECT_EQ(MoveTowards(9.0f, 10.0f, 3.0f), 10.0f);
    EXPECT_EQ(MoveTowards(-9.0f, -10.0f, 3.0f), -10.0f);
}

TEST(MathInterpolation, MoveTowardsWithAZeroOrNegativeStepStays)
{
    EXPECT_EQ(MoveTowards(1.0f, 5.0f, 0.0f), 1.0f);
    EXPECT_EQ(MoveTowards(1.0f, 5.0f, -2.0f), 1.0f);
    EXPECT_EQ(MoveTowards(1.0f, -5.0f, -2.0f), 1.0f);
}

TEST(MathInterpolation, MoveTowardsWithANaNStepStays)
{
    EXPECT_EQ(MoveTowards(1.0f, 5.0f, std::numeric_limits<float>::quiet_NaN()), 1.0f);
}

TEST(MathInterpolation, MoveTowardsWithAnInfiniteStepReachesTheTarget)
{
    EXPECT_EQ(MoveTowards(1.0f, 5.0f, std::numeric_limits<float>::infinity()), 5.0f);
    EXPECT_EQ(MoveTowards(1.0f, -5.0f, std::numeric_limits<float>::infinity()), -5.0f);
}

TEST(MathInterpolation, MoveTowardsAcrossADistanceThatOverflowsMovesOneStep)
{
    constexpr float kMax = std::numeric_limits<float>::max();
    EXPECT_EQ(MoveTowards(-kMax, kMax, kMax), 0.0f);
    EXPECT_EQ(MoveTowards(kMax, -kMax, kMax), 0.0f);
}

static_assert(MoveTowards(0.0f, 10.0f, 3.0f) == 3.0f, "MoveTowards is usable in a constant expression");

// ---------------------------------------------------------------------------
// SmoothStep
// ---------------------------------------------------------------------------

TEST(MathInterpolation, SmoothStepAtEdges)
{
    EXPECT_FLOAT_EQ(SmoothStep(0.0f, 1.0f, 0.0f), 0.0f);
    EXPECT_FLOAT_EQ(SmoothStep(0.0f, 1.0f, 1.0f), 1.0f);
}

TEST(MathInterpolation, SmoothStepAtHalf)
{
    EXPECT_FLOAT_EQ(SmoothStep(0.0f, 1.0f, 0.5f), 0.5f);
}

// ---------------------------------------------------------------------------
// SmootherStep, Fract, Wrap
// ---------------------------------------------------------------------------

TEST(MathInterpolation, SmootherStepMeetsTheEdgesFlatterThanSmoothStep)
{
    EXPECT_FLOAT_EQ(SmootherStep(0.0f, 1.0f, 0.0f), 0.0f);
    EXPECT_FLOAT_EQ(SmootherStep(0.0f, 1.0f, 1.0f), 1.0f);
    EXPECT_FLOAT_EQ(SmootherStep(2.0f, 4.0f, 3.0f), 0.5f);
    EXPECT_FLOAT_EQ(SmootherStep(0.0f, 1.0f, 0.1f), 0.00856f);
    EXPECT_LT(SmootherStep(0.0f, 1.0f, 0.1f), SmoothStep(0.0f, 1.0f, 0.1f));
}

TEST(MathInterpolation, FractWrapsNegativeInputsUpward)
{
    EXPECT_FLOAT_EQ(Fract(1.25f), 0.25f);
    EXPECT_FLOAT_EQ(Fract(-0.25f), 0.75f);
}

// The double form keeps the fraction of a large value, which fp32 holds only to about 3e-5 at 390.
TEST(MathInterpolation, FractOfADoubleKeepsItsFractionPastTheFloatPrecision)
{
    EXPECT_NEAR(Fract(300032.0 * 0.0013), 0.0416, 1e-9);
    EXPECT_DOUBLE_EQ(Fract(-0.25), 0.75);
}

TEST(MathInterpolation, WrapFoldsIntoThePeriodAndPassesANonPositivePeriod)
{
    EXPECT_FLOAT_EQ(Wrap(7.0f, 3.0f), 1.0f);
    EXPECT_FLOAT_EQ(Wrap(-1.0f, 3.0f), 2.0f);
    EXPECT_FLOAT_EQ(Wrap(5.0f, 0.0f), 5.0f);
}

// The double form keeps a remainder that a float loses: 300,032.015625 m has no float, and fmod does not round.
TEST(MathInterpolation, WrapOfADoubleKeepsTheExactRemainderFarOut)
{
    EXPECT_EQ(Wrap(300032.0, 0.234375), 0.125);
    EXPECT_EQ(Wrap(-300032.0, 0.234375), 0.109375);
    EXPECT_EQ(Wrap(300032.015625, 0.25), 0.015625);
    EXPECT_EQ(Wrap(-300032.015625, 0.25), 0.234375);
    EXPECT_EQ(Wrap(5.0, 0.0), 5.0);
}

// ---------------------------------------------------------------------------
// LerpColorARGB
// ---------------------------------------------------------------------------

TEST(MathInterpolation, LerpColorBlackToWhiteAtHalf)
{
    uint32_t result = LerpColorARGB(0xFF000000u, 0xFFFFFFFFu, 0.5f);
    EXPECT_EQ(result, 0xFF808080u);
}

TEST(MathInterpolation, LerpColorSameColorReturnsIdentity)
{
    uint32_t color = 0xAABBCCDDu;
    EXPECT_EQ(LerpColorARGB(color, color, 0.0f), color);
    EXPECT_EQ(LerpColorARGB(color, color, 0.5f), color);
    EXPECT_EQ(LerpColorARGB(color, color, 1.0f), color);
}

TEST(MathInterpolation, LerpColorAlphaChannel)
{
    uint32_t result = LerpColorARGB(0x00FF0000u, 0xFFFF0000u, 0.5f);
    uint32_t alpha = (result >> 24) & 0xFFu;
    EXPECT_NEAR(static_cast<float>(alpha), 128.0f, 1.0f);
    uint32_t red = (result >> 16) & 0xFFu;
    EXPECT_EQ(red, 0xFFu);
}

// GitHub #766. css-color-4 13.3 interpolates colours in PREMULTIPLIED alpha.
// The `transparent` keyword is rgba(0, 0, 0, 0), so interpolating toward it
// without premultiplying drags every channel toward zero and the colour goes
// dark on its way out. Chrome resolves red -> transparent at 50% to
// rgba(255, 0, 0, 0.5); un-premultiplied arithmetic gives rgba(128, 0, 0, 0.5).
TEST(MathInterpolation, LerpColorToTransparentKeepsChannelsAtChromesValue)
{
    const uint32_t result = LerpColorARGB(0xFFFF0000u, 0x00000000u, 0.5f);
    EXPECT_EQ(result, 0x80FF0000u);
}

// The channels holding is the whole property, not an artefact of t = 0.5: a
// premultiplied fade keeps the visible colour constant and moves only alpha.
TEST(MathInterpolation, LerpColorToTransparentHoldsHueAcrossTheFade)
{
    for (float t : {0.25f, 0.5f, 0.75f})
    {
        const uint32_t result = LerpColorARGB(0xFF3366CCu, 0x00000000u, t);
        EXPECT_EQ((result >> 16) & 0xFFu, 0x33u) << "t=" << t;
        EXPECT_EQ((result >> 8) & 0xFFu, 0x66u) << "t=" << t;
        EXPECT_EQ(result & 0xFFu, 0xCCu) << "t=" << t;
    }
}

// Both endpoints fully transparent: premultiplied space has no colour left to
// un-premultiply, and dividing by the zero result alpha must not escape.
TEST(MathInterpolation, LerpColorBetweenTransparentEndpointsStaysTransparent)
{
    EXPECT_EQ(LerpColorARGB(0x00FF0000u, 0x0000FF00u, 0.5f), 0x00000000u);
}

// The tests above all fade toward a transparent BLACK, so on their own they are
// also satisfied by a rule that merely leaves channels alone while alpha moves.
// Fading to a transparent BLUE separates the two: a zero-alpha endpoint
// contributes no colour at all, so the result stays pure red rather than
// picking up the blue. Chrome 150 resolves
//   rgba(255,0,0,1) -> rgba(0,0,255,0) at 50%  =>  rgba(255, 0, 0, 0.5)
// where un-premultiplied arithmetic gives rgba(128, 0, 128, 0.5).
TEST(MathInterpolation, LerpColorToATransparentNonBlackTakesNoColourFromIt)
{
    const uint32_t result = LerpColorARGB(0xFFFF0000u, 0x000000FFu, 0.5f);
    EXPECT_EQ(result, 0x80FF0000u);
}

// The general case: both alphas non-zero and unequal, so the un-premultiply
// divisor is neither 1 nor the endpoint alpha and every channel moves. Chrome
// 150 resolves
//   rgba(255,0,0,1) -> rgba(0,0,255,0.2) at 50%  =>  rgba(213, 0, 43, 0.6)
// where un-premultiplied arithmetic gives rgba(128, 0, 128, 0.6).
TEST(MathInterpolation, LerpColorBetweenPartialAlphasMatchesChrome)
{
    // 0.2 alpha is 51/255; Chrome's reported 0.6 result alpha is 153/255.
    const uint32_t result = LerpColorARGB(0xFFFF0000u, 0x330000FFu, 0.5f);
    EXPECT_EQ((result >> 24) & 0xFFu, 153u);
    EXPECT_EQ((result >> 16) & 0xFFu, 213u);
    EXPECT_EQ((result >> 8) & 0xFFu, 0u);
    EXPECT_EQ(result & 0xFFu, 43u);
}

// ---------------------------------------------------------------------------
// EvalEasing
// ---------------------------------------------------------------------------

TEST(MathInterpolation, EvalEasingLinear)
{
    EXPECT_FLOAT_EQ(EvalEasing(EasingFunction::Linear, 0.0f), 0.0f);
    EXPECT_FLOAT_EQ(EvalEasing(EasingFunction::Linear, 1.0f), 1.0f);
    EXPECT_FLOAT_EQ(EvalEasing(EasingFunction::Linear, 0.5f), 0.5f);
}

TEST(MathInterpolation, EvalEasingBoundaryConditions)
{
    const EasingFunction functions[] = {
        EasingFunction::Ease,
        EasingFunction::EaseIn,
        EasingFunction::EaseOut,
        EasingFunction::EaseInOut};

    for (auto fn : functions)
    {
        EXPECT_NEAR(EvalEasing(fn, 0.0f), 0.0f, 1e-5f);
        EXPECT_NEAR(EvalEasing(fn, 1.0f), 1.0f, 1e-5f);
    }
}

TEST(MathInterpolation, EvalEasingMonotonicity)
{
    const EasingFunction functions[] = {
        EasingFunction::Linear,
        EasingFunction::Ease,
        EasingFunction::EaseIn,
        EasingFunction::EaseOut,
        EasingFunction::EaseInOut};

    constexpr int kSamples = 50;
    for (auto fn : functions)
    {
        float prev = EvalEasing(fn, 0.0f);
        for (int i = 1; i <= kSamples; ++i)
        {
            float t = static_cast<float>(i) / static_cast<float>(kSamples);
            float curr = EvalEasing(fn, t);
            EXPECT_GE(curr, prev - 1e-5f)
                << "Monotonicity violated at t=" << t
                << " for easing " << static_cast<int>(fn);
            prev = curr;
        }
    }
}

// ---------------------------------------------------------------------------
// CubicBezierEval
// ---------------------------------------------------------------------------

TEST(MathInterpolation, CubicBezierLinearIdentity)
{
    constexpr int kSamples = 20;
    for (int i = 0; i <= kSamples; ++i)
    {
        float t = static_cast<float>(i) / static_cast<float>(kSamples);
        float y = CubicBezierEval(0.0f, 0.0f, 1.0f, 1.0f, t);
        EXPECT_NEAR(y, t, 0.02f) << "Linear bezier diverges at t=" << t;
    }
}

TEST(MathInterpolation, CubicBezierBoundaries)
{
    EXPECT_FLOAT_EQ(CubicBezierEval(0.25f, 0.1f, 0.25f, 1.0f, 0.0f), 0.0f);
    EXPECT_FLOAT_EQ(CubicBezierEval(0.25f, 0.1f, 0.25f, 1.0f, 1.0f), 1.0f);
    EXPECT_FLOAT_EQ(CubicBezierEval(0.42f, 0.0f, 0.58f, 1.0f, 0.0f), 0.0f);
    EXPECT_FLOAT_EQ(CubicBezierEval(0.42f, 0.0f, 0.58f, 1.0f, 1.0f), 1.0f);
}

// ---------------------------------------------------------------------------
// TryFloorToInteger, TryCeilToInteger
// ---------------------------------------------------------------------------

TEST(MathInterpolation, TryFloorToIntegerRefusesNaNAndTheInfinities)
{
    for (const float bad : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                            -std::numeric_limits<float>::infinity()})
    {
        int32_t signedOut = 7;
        uint32_t unsignedOut = 7;
        EXPECT_FALSE(TryFloorToInteger(bad, signedOut)) << bad;
        EXPECT_FALSE(TryCeilToInteger(bad, unsignedOut)) << bad;
        EXPECT_FALSE(TryFloorToInteger(static_cast<double>(bad), signedOut)) << bad;
        EXPECT_EQ(signedOut, 7);
        EXPECT_EQ(unsignedOut, 7u);
    }
}

TEST(MathInterpolation, TryFloorToIntegerHoldsTheLastFloatBelowEachBoundAndRefusesTheBound)
{
    int32_t signedOut = 0;
    EXPECT_TRUE(TryFloorToInteger(2147483520.0f, signedOut)); // the largest float below 2^31
    EXPECT_EQ(signedOut, 2147483520);
    EXPECT_FALSE(TryFloorToInteger(2147483648.0f, signedOut));
    EXPECT_TRUE(TryFloorToInteger(-2147483648.0f, signedOut));
    EXPECT_EQ(signedOut, std::numeric_limits<int32_t>::min());
    EXPECT_FALSE(TryFloorToInteger(-2147483904.0f, signedOut)); // the next float below -2^31
    EXPECT_TRUE(TryFloorToInteger(2147483647.5, signedOut));
    EXPECT_EQ(signedOut, std::numeric_limits<int32_t>::max());
    EXPECT_FALSE(TryFloorToInteger(2147483648.0, signedOut));
    EXPECT_TRUE(TryFloorToInteger(-2147483648.0, signedOut));
    EXPECT_EQ(signedOut, std::numeric_limits<int32_t>::min());
    EXPECT_FALSE(TryFloorToInteger(-2147483649.0, signedOut));
    EXPECT_TRUE(TryCeilToInteger(2147483646.5, signedOut));
    EXPECT_EQ(signedOut, std::numeric_limits<int32_t>::max());

    uint32_t unsignedOut = 0;
    EXPECT_TRUE(TryCeilToInteger(4294967040.0f, unsignedOut)); // the largest float below 2^32
    EXPECT_EQ(unsignedOut, 4294967040u);
    EXPECT_FALSE(TryCeilToInteger(4294967296.0f, unsignedOut));
    EXPECT_FALSE(TryFloorToInteger(-0.5f, unsignedOut));
    EXPECT_TRUE(TryCeilToInteger(-0.5f, unsignedOut));
    EXPECT_EQ(unsignedOut, 0u);
}

TEST(MathInterpolation, TryFloorToIntegerGivesZeroForNegativeZero)
{
    int32_t signedOut = 7;
    uint32_t unsignedOut = 7;
    EXPECT_TRUE(TryFloorToInteger(-0.0f, signedOut));
    EXPECT_TRUE(TryCeilToInteger(-0.0f, unsignedOut));
    EXPECT_EQ(signedOut, 0);
    EXPECT_EQ(unsignedOut, 0u);
    EXPECT_TRUE(TryFloorToInteger(-1.5f, signedOut));
    EXPECT_EQ(signedOut, -2);
    EXPECT_TRUE(TryCeilToInteger(2.1f, unsignedOut));
    EXPECT_EQ(unsignedOut, 3u);
}

// ---------------------------------------------------------------------------
// WeightedKeyBezier
// ---------------------------------------------------------------------------

namespace
{

// The players' formula before it had one home (AnimationSampling.cpp, ClipPlayerNode.cpp), clamp as glm::clamp.
float FormerKeyBezier(float v0, float outTangent, float outWeight, float v1, float inTangent, float inWeight, float dt,
                      float alpha)
{
    const float c0dt = dt * std::min(std::max(outWeight, 0.05f), 0.49f);
    const float c1dt = dt * std::min(std::max(inWeight, 0.05f), 0.49f);
    const float c0 = v0 + outTangent * c0dt;
    const float c1 = v1 - inTangent * c1dt;
    const float u2 = alpha * alpha;
    const float u3 = u2 * alpha;
    const float inv = 1.0f - alpha;
    const float inv2 = inv * inv;
    const float inv3 = inv2 * inv;
    return inv3 * v0 + 3.0f * inv2 * alpha * c0 + 3.0f * inv * u2 * c1 + u3 * v1;
}

} // namespace

// The one key curve gives the bits the players gave, over values, both slopes, weights in and out of the limit, and
// times.
TEST(MathInterpolation, WeightedKeyBezierKeepsThePlayersBits)
{
    const float values[] = {-3.5f, 0.0f, 0.7071068f, 2.0f};
    const float slopes[] = {-4.0f, 0.0f, 0.333f, 1.5f};
    const float weights[] = {-1.0f, 0.0f, 0.02f, 0.05f, 1.0f / 3.0f, 0.49f, 0.7f, 2.0f};
    const float durations[] = {0.016f, 0.4f, 3.0f};
    uint32_t compared = 0;
    for (float v0 : values)
        for (float v1 : values)
            for (float outSlope : slopes)
                for (float inSlope : slopes)
                    for (float outWeight : weights)
                        for (float inWeight : weights)
                            for (float dt : durations)
                                for (uint32_t step = 0; step <= 16u; ++step)
                                {
                                    const float alpha = static_cast<float>(step) / 16.0f;
                                    const float expected =
                                        FormerKeyBezier(v0, outSlope, outWeight, v1, inSlope, inWeight, dt, alpha);
                                    const float actual =
                                        WeightedKeyBezier(v0, outSlope, outWeight, v1, inSlope, inWeight, dt, alpha);
                                    ASSERT_EQ(std::bit_cast<uint32_t>(actual), std::bit_cast<uint32_t>(expected))
                                        << v0 << " " << v1 << " " << outSlope << " " << inSlope << " " << outWeight
                                        << " " << inWeight << " " << dt << " " << alpha;
                                    ++compared;
                                }
    EXPECT_EQ(compared, 4u * 4u * 4u * 4u * 8u * 8u * 3u * 17u);
}
