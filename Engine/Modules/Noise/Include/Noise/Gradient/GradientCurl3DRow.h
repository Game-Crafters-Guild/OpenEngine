#pragma once

#include "Mathematics/Float8.h"
#include "Mathematics/Uint32x8.h"
#include "Noise/Gradient/GradientCurl3D.h"

#include <array>
#include <cstddef>
#include <cstdint>

// ---- Curl of 3D gradient noise, eight points at a time ----------------------
//
// The row form of GradientCurl3D for loops over many points (particles). Each lane
// has the bits of the scalar call: the same IEEE operations in the same order. Work
// that the three potentials share is done once: an axis is wrapped into its cell and
// faded once, where the scalar form does it for each potential.

namespace GameEngine::Noise
{

/// The three components of eight vectors, one component in each Float8.
using Float8Vector3 = std::array<Mathematics::Float8, 3>;
/// The three components of eight whole-cell offsets. A negative offset is its two's complement.
using Uint32x8Vector3 = std::array<Mathematics::Uint32x8, 3>;

namespace GradientCurl3DRowDetail
{
using Mathematics::Float8;
using Mathematics::Uint32x8;

/// One axis of eight points in their lattice cells. Element 0 is the lower corner, element 1 the upper one.
struct AxisCells
{
    /// The lattice coordinate of the corner, in [0, 255].
    std::array<Uint32x8, 2> Corner;
    /// From the corner to the point, in cells.
    std::array<Float8, 2> Delta;
    /// The corner's share of the sample, and its slope along the axis.
    std::array<Float8, 2> Weight;
    std::array<Float8, 2> WeightSlope;
};

/// GradientCurl3DDetail::PotentialGradient's split of one axis, and GradientNoise3DDetail::EvaluateCell's fade of it.
inline AxisCells GE_VECTORCALL MakeAxisCells(Float8 coordinate, Uint32x8 latticeOffset)
{
    const Float8 one = Float8::Broadcast(1.0f);
    const Float8 period = Float8::Broadcast(GradientCurl3DDetail::kPeriod);
    // Math::Wrap without fmod. The period is a power of two, so only the subtraction rounds, and it rounds the same
    // sum as Math::Wrap. The quotient of a subnormal coordinate can round to zero and leave a negative remainder, which
    // FromWhole does not take.
    const Float8 remainder =
        coordinate - Float8::Floor(coordinate * Float8::Broadcast(1.0f / GradientCurl3DDetail::kPeriod)) * period;
    const Float8 wrapped = Float8::Select(remainder < Float8::Broadcast(0.0f), remainder + period, remainder);
    const Float8 whole = Float8::Floor(wrapped);
    const Uint32x8 cell = Uint32x8::FromWhole(whole) + latticeOffset;
    const Uint32x8 lastCell = Uint32x8::Broadcast(255u);

    // The fraction is in [0, 1), so the scalar fade's clamp has no effect.
    const Float8 t = wrapped - whole;
    const Float8 tMinusOne = t - one;
    const Float8 fade = t * t * t *
                        Float8::MulAdd(t, Float8::MulAdd(t, Float8::Broadcast(6.0f), Float8::Broadcast(-15.0f)),
                                       Float8::Broadcast(10.0f));
    const Float8 fadeSlope = Float8::Broadcast(30.0f) * t * t * tMinusOne * tMinusOne;
    return {.Corner = {cell & lastCell, (cell + Uint32x8::Broadcast(1u)) & lastCell},
            .Delta = {t, tMinusOne},
            .Weight = {one - fade, fade},
            .WeightSlope = {Float8::Broadcast(-1.0f) * fadeSlope, fadeSlope}};
}

/// GradientCurl3DDetail::Hash in each lane.
inline Uint32x8 GE_VECTORCALL Hash(Uint32x8 x)
{
    x = x ^ (x >> 16);
    x = x * Uint32x8::Broadcast(0x7feb352du);
    x = x ^ (x >> 15);
    x = x * Uint32x8::Broadcast(0x846ca68bu);
    return x ^ (x >> 16);
}

/// The edge-midpoint gradient that EvaluateCell takes from each hash: the axis `hash % 3` is zero, and bits 2 and
/// 3 are the signs of the other two axes in order.
inline Float8Vector3 GE_VECTORCALL CornerGradient(Uint32x8 hash)
{
    const Float8 zero = Float8::Broadcast(0.0f);
    const Float8 minusOne = Float8::Broadcast(-1.0f);
    const Float8 firstSign = Float8::FlipSignWhereLowBitSet(minusOne, (hash >> 2).AsFloatBits());
    const Float8 secondSign = Float8::FlipSignWhereLowBitSet(minusOne, (hash >> 3).AsFloatBits());
    // The product with the inverse of 3 modulo 2^32 puts the remainders 0, 2 and 1 in the lower, the middle and the
    // upper third of the range.
    const Uint32x8 third = hash * Uint32x8::Broadcast(0xaaaaaaabu);
    const auto remainderNotZero = Uint32x8::Broadcast(0x55555555u) < third;
    const auto remainderOne = Uint32x8::Broadcast(0xaaaaaaaau) < third;
    return {Float8::Select(remainderNotZero, firstSign, zero),
            Float8::Select(remainderOne, zero, Float8::Select(remainderNotZero, secondSign, firstSign)),
            Float8::Select(remainderOne, secondSign, Float8::Select(remainderNotZero, zero, secondSign))};
}

/// The slopes of one seeded potential along its first two axes. The curl does not read the third.
struct PotentialSlopes
{
    Float8 First;
    Float8 Second;
};

/// GradientCurl3DDetail::PotentialGradient over the axes in the order given.
inline PotentialSlopes PotentialGradient(const AxisCells& first, const AxisCells& second, const AxisCells& third,
                                         std::uint32_t seed)
{
    using GradientCurl3DDetail::kAxisPrimes;
    std::array<Uint32x8, 2> firstHash;
    std::array<Uint32x8, 2> secondHash;
    std::array<Uint32x8, 2> thirdHash;
    for (std::size_t upper = 0; upper < 2; ++upper)
    {
        firstHash[upper] = Uint32x8::Broadcast(seed) ^ first.Corner[upper] * Uint32x8::Broadcast(kAxisPrimes[0]);
        secondHash[upper] = second.Corner[upper] * Uint32x8::Broadcast(kAxisPrimes[1]);
        thirdHash[upper] = third.Corner[upper] * Uint32x8::Broadcast(kAxisPrimes[2]);
    }
    PotentialSlopes slopes;
    for (std::size_t corner = 0; corner < 8; ++corner)
    {
        const std::size_t i = corner & 1u;
        const std::size_t j = (corner >> 1) & 1u;
        const std::size_t k = corner >> 2;
        const Float8Vector3 gradient = CornerGradient(Hash(firstHash[i] ^ secondHash[j] ^ thirdHash[k]));
        // Vector3::Dot(gradient, delta).
        const Float8 dot = Float8::MulAdd(
            gradient[2], third.Delta[k], Float8::MulAdd(gradient[0], first.Delta[i], gradient[1] * second.Delta[j]));
        const Float8 weight = first.Weight[i] * second.Weight[j] * third.Weight[k];
        const Float8 firstSlope = first.WeightSlope[i] * second.Weight[j] * third.Weight[k];
        const Float8 secondSlope = second.WeightSlope[j] * first.Weight[i] * third.Weight[k];
        slopes.First = slopes.First + Float8::MulAdd(gradient[0], weight, dot * firstSlope);
        slopes.Second = slopes.Second + Float8::MulAdd(gradient[1], weight, dot * secondSlope);
    }
    return slopes;
}
} // namespace GradientCurl3DRowDetail

/// GradientCurl3D at eight points: lane i is GradientCurl3D(point i, offset i, seed), bit for bit. A lane with a
/// non-finite point gives zero and does not change the other lanes.
inline Float8Vector3 GradientCurl3DRow(const Float8Vector3& point, const Uint32x8Vector3& latticeOffset,
                                       std::uint32_t seed)
{
    using GradientCurl3DRowDetail::AxisCells;
    using GradientCurl3DRowDetail::PotentialSlopes;
    using Mathematics::Float8;
    const Float8 zero = Float8::Broadcast(0.0f);
    // x - x is zero for a finite x and NaN for the others.
    const auto finite = (point[0] - point[0]) + (point[1] - point[1]) + (point[2] - point[2]) <= zero;
    std::array<AxisCells, 3> axes;
    for (std::size_t axis = 0; axis < 3; ++axis)
        axes[axis] =
            GradientCurl3DRowDetail::MakeAxisCells(Float8::Select(finite, point[axis], zero), latticeOffset[axis]);
    // Each potential reads the point with its axes rotated, so the three are independent.
    std::array<PotentialSlopes, 3> potentials;
    for (std::uint32_t component = 0; component < 3; ++component)
        potentials[component] = GradientCurl3DRowDetail::PotentialGradient(
            axes[(component + 1) % 3], axes[(component + 2) % 3], axes[component],
            GradientCurl3DDetail::Hash(seed + component * 0x9e3779b9u));
    return {Float8::Select(finite, potentials[2].Second - potentials[1].First, zero),
            Float8::Select(finite, potentials[0].Second - potentials[2].First, zero),
            Float8::Select(finite, potentials[1].Second - potentials[0].First, zero)};
}

} // namespace GameEngine::Noise
