#pragma once

#include "Mathematics/MulAdd.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace GameEngine::Math
{

namespace FloatToIntegerDetail
{

// 2^digits of `Integer` as a `Float`: exact, and one past the largest value that `Integer` holds.
template <typename Integer, typename Float>
constexpr Float IntegerRangeEnd()
{
    Float end = 1;
    for (int bit = 0; bit < std::numeric_limits<Integer>::digits; ++bit)
        end *= 2;
    return end;
}

// `whole` (a float with no fraction, or NaN, or an infinity) as an `Integer`. NaN fails both compares.
template <typename Integer, typename Float>
bool TryWholeToInteger(Float whole, Integer& outValue)
{
    constexpr Float kEnd = IntegerRangeEnd<Integer, Float>();
    constexpr Float kStart = std::numeric_limits<Integer>::is_signed ? -kEnd : Float(0);
    if (!(whole >= kStart && whole < kEnd))
        return false;
    outValue = static_cast<Integer>(whole);
    return true;
}

} // namespace FloatToIntegerDetail

/// The floor of `value` as an `Integer`. False, with `outValue` unchanged, for NaN, an infinity or a floor
/// that `Integer` does not hold: the cast of such a value is undefined, and CPUs give different results.
template <typename Integer, typename Float>
bool TryFloorToInteger(Float value, Integer& outValue)
{
    return FloatToIntegerDetail::TryWholeToInteger(std::floor(value), outValue);
}

/// The ceiling of `value` as an `Integer`. False, with `outValue` unchanged, as TryFloorToInteger.
template <typename Integer, typename Float>
bool TryCeilToInteger(Float value, Integer& outValue)
{
    return FloatToIntegerDetail::TryWholeToInteger(std::ceil(value), outValue);
}

/// Return the fallback for infinity or NaN.
[[nodiscard]] inline float FiniteOr(float value, float fallback) noexcept
{
    return std::isfinite(value) ? value : fallback;
}

constexpr float Lerp(float a, float b, float t) { return MulAdd(b - a, t, a); }
constexpr float InverseLerp(float a, float b, float v) { return (b != a) ? (v - a) / (b - a) : 0.0f; }
constexpr float Clamp01(float t) { return t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t); }

/// current moved toward target by at most maxStep. maxStep is a distance for one call, in the
/// unit of current and target: multiply a rate by the time step. The result never passes
/// target. A zero, negative or NaN maxStep returns current.
constexpr float MoveTowards(float current, float target, float maxStep)
{
    if (!(maxStep > 0.0f))
        return current;
    const float delta = target - current;
    if (delta > maxStep)
        return current + maxStep;
    if (delta < -maxStep)
        return current - maxStep;
    return target;
}

constexpr float SmoothStep(float edge0, float edge1, float x)
{
    float t = Clamp01((x - edge0) / (edge1 - edge0));
    return t * t * MulAdd(-2.0f, t, 3.0f);
}

// The quintic step: like SmoothStep, with zero first and second derivatives at
// both edges.
constexpr float SmootherStep(float edge0, float edge1, float x)
{
    float t = Clamp01((x - edge0) / (edge1 - edge0));
    return t * t * t * MulAdd(t, MulAdd(t, 6.0f, -15.0f), 10.0f);
}

// The fractional part, in [0, 1): x - floor(x). Negative inputs wrap upward
// (Fract(-0.25) is 0.75), as in shading languages.
inline float Fract(float x) { return x - std::floor(x); }
inline double Fract(double x) { return x - std::floor(x); }

// value wrapped into [0, period): fmod, then a negative remainder moves up by
// one period (a remainder within rounding of zero can land on period itself).
// A period of zero or less returns value unchanged.
inline float Wrap(float value, float period)
{
    if (period <= 0.0f)
        return value;
    float wrapped = std::fmod(value, period);
    if (wrapped < 0.0f)
        wrapped += period;
    return wrapped;
}
inline double Wrap(double value, double period)
{
    if (period <= 0.0)
        return value;
    double wrapped = std::fmod(value, period);
    if (wrapped < 0.0)
        wrapped += period;
    return wrapped;
}

constexpr float Remap(float inMin, float inMax, float outMin, float outMax, float v)
{
    float t = InverseLerp(inMin, inMax, v);
    return Lerp(outMin, outMax, t);
}

/// The shortest and the longest handle of an animation key, as a share of the duration of the key's segment.
inline constexpr float kMinKeyHandleWeight = 0.05f;
inline constexpr float kMaxKeyHandleWeight = 0.49f;

/// `weight` held in [kMinKeyHandleWeight, kMaxKeyHandleWeight]. A NaN weight stays NaN.
constexpr float ClampKeyHandleWeight(float weight)
{
    return std::clamp(weight, kMinKeyHandleWeight, kMaxKeyHandleWeight);
}

/// The value at `alpha` in [0, 1] of an animation key segment from v0 to v1 that lasts `dt` seconds: a cubic Bezier
/// in value at a linear time. Each inner control point lies along its key's slope (units per second) by the key's
/// handle weight, held by ClampKeyHandleWeight, of `dt`. At a weight of one third it is the cubic Hermite spline.
/// animation_skinning.comp holds a copy.
inline float WeightedKeyBezier(float v0,
                               float outSlope,
                               float outWeight,
                               float v1,
                               float inSlope,
                               float inWeight,
                               float dt,
                               float alpha)
{
    const float c0dt = dt * ClampKeyHandleWeight(outWeight);
    const float c1dt = dt * ClampKeyHandleWeight(inWeight);
    const float c0 = v0 + outSlope * c0dt;
    const float c1 = v1 - inSlope * c1dt;
    const float u2 = alpha * alpha;
    const float u3 = u2 * alpha;
    const float inv = 1.0f - alpha;
    const float inv2 = inv * inv;
    const float inv3 = inv2 * inv;
    return inv3 * v0 + 3.0f * inv2 * alpha * c0 + 3.0f * inv * u2 * c1 + u3 * v1;
}

// Interpolates two 0xAARRGGBB colours in PREMULTIPLIED alpha, as css-color-4
// 13.3 requires: each colour's channels are scaled by its own alpha, the
// results are interpolated, and the interpolated channels are divided back out
// by the interpolated alpha.
//
// The premultiply step is what keeps a colour's hue constant while it fades.
// CSS `transparent` is rgba(0, 0, 0, 0), so interpolating channels directly
// would pull them toward black on the way out and the element would darken
// rather than simply disappear.
inline uint32_t LerpColorARGB(uint32_t a, uint32_t b, float t)
{
    auto channel = [](uint32_t c, int shift) -> float {
        return static_cast<float>((c >> shift) & 0xFFu);
    };
    auto pack = [](float v) -> uint32_t {
        return static_cast<uint32_t>(std::clamp(v + 0.5f, 0.0f, 255.0f));
    };

    const float aA = channel(a, 24);
    const float bA = channel(b, 24);
    const float outA = Lerp(aA, bA, t);
    // Fully transparent result: premultiplied space holds no colour to recover,
    // and un-premultiplying would divide by zero.
    if (outA <= 0.0f)
        return 0u;

    const float aWeight = aA * (1.0f / 255.0f);
    const float bWeight = bA * (1.0f / 255.0f);
    const float unPremultiply = 255.0f / outA;

    auto lerpChannel = [&](int shift) -> uint32_t {
        const float premultiplied =
            Lerp(channel(a, shift) * aWeight, channel(b, shift) * bWeight, t);
        return pack(premultiplied * unPremultiply);
    };

    return (pack(outA) << 24) |
           (lerpChannel(16) << 16) |
           (lerpChannel(8) << 8) |
            lerpChannel(0);
}

} // namespace GameEngine::Math
