#pragma once

#include "Components/Terrain/TerrainSurfaceRules.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Transcendental.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <span>

namespace GameEngine::TerrainECS
{

// ---- Surface rule evaluation ------------------------------------------------
//
// Pure maths over one authored rule row: no terrain, no modifier, no splat. The
// bake supplies a texel's measurements and gets back a weight; what that weight
// then does to the splat belongs to the bake.
//
// Split out of the bake TU for two reasons. It is the part worth testing on its
// own — band edges, curve shapes, unit conversions and the AND product are all
// hand-checkable — and it is the part the GPU splat kernel has to reproduce
// expression for expression when rules reach it, which is far easier against a
// function than against a loop nested in a texel walk.

// A texel's measurements, computed once per texel by the bake and reused by
// every rule row and condition that reads them.
inline constexpr float32 kDegreesPerRadian = 180.0f / std::numbers::pi_v<float32>;

struct TerrainRuleSample
{
    // `1 - max(N.y, 0)` off the heightfield's own normal — 0 flat, 1 steep. NOT a
    // geometric cosine: the heightfield stores height normalized to [0, 1] while the
    // sample spacing is in metres, so this quantity is squashed by the terrain's
    // HeightScale and a threshold in it means a different ANGLE on every terrain.
    // Authored rows should band SlopeDegrees below; this is kept only because the
    // condition kind is shipped and a scene may already carry it.
    float32 SlopeNormalized = 0.0f;
    // The true surface angle from horizontal, in degrees over [0, 90] — measured
    // from the gradient with height scaled back into metres. Independently
    // computed rather than derived from SlopeNormalized, because the conversion
    // between them is the terrain's HeightScale and a rule row does not carry it.
    float32 SlopeDegrees = 0.0f;
    // Meters above the terrain's base: the normalized height sample times
    // HeightScale. NOT world-space Y: the terrain entity's own Y translation is
    // not folded in, matching the other modifier effects.
    float32 HeightMeters = 0.0f;
    // World XZ, for the noise field.
    float32 WorldX = 0.0f;
    float32 WorldZ = 0.0f;
    // Absolute latitude in degrees over [0, 90]. A flat terrain has none and reads 0.
    float32 LatitudeDegrees = 0.0f;
};

// Build a texel's measurements from what the bake already has in hand: the
// heightfield normal at the texel, the normalized height sample, and the two
// scales that turn normalized quantities into authorable ones.
//
// A function rather than nine assignments in the texel walk, because the unit
// conversions are the part most likely to drift from the GPU mirror and the
// mirror is far easier to hold against a function. It stays free of terrain and
// modifier types for the same reason the rest of this header does — everything
// it needs is a float.
inline TerrainRuleSample MakeTerrainRuleSample(float32 normalX, float32 normalY, float32 normalZ,
                                               float32 sampleHeight, float32 heightScale,
                                               float32 worldX, float32 worldZ)
{
    TerrainRuleSample sample{};
    sample.SlopeNormalized = 1.0f - std::max(normalY, 0.0f);
    // The gradient the normal came from, with height taken back into metres —
    // the angle a person means by "34 degrees". normalY is strictly positive (it
    // is 1 before normalizing).
    const float32 invY = 1.0f / normalY;
    const float32 gradX = -normalX * invY * heightScale;
    const float32 gradZ = -normalZ * invY * heightScale;
    sample.SlopeDegrees =
        Math::Atan(std::sqrt(gradX * gradX + gradZ * gradZ)) * kDegreesPerRadian;
    // Terrain-local meters: the normalized sample scaled back up, with no terrain
    // entity translation folded in.
    sample.HeightMeters = sampleHeight * heightScale;
    sample.WorldX = worldX;
    sample.WorldZ = worldZ;
    return sample;
}

// The measurements that a set of rule rows reads. A sample need not compute the others.
struct TerrainRuleMeasurements
{
    bool SlopeNormalized = true;
    bool SlopeDegrees = true;
    bool HeightMeters = true;
    bool LatitudeDegrees = true;
    // The rows sample the noise field at the texel's position.
    bool Noise = true;
};

// The measurements that the conditions of `rules` read: each condition up to its rule's clamped count.
inline TerrainRuleMeasurements TerrainRuleMeasurementsOf(std::span<const Components::TerrainSurfaceRule> rules)
{
    using Kind = Components::TerrainRuleConditionKind;
    TerrainRuleMeasurements read{false, false, false, false, false};
    for (const Components::TerrainSurfaceRule& rule : rules)
    {
        const uint32 conditionCount = std::min<uint32>(rule.ConditionCount, Components::kMaxTerrainRuleConditions);
        for (uint32 i = 0; i < conditionCount; ++i)
        {
            const Kind kind = rule.Conditions[i].Kind;
            read.SlopeNormalized = read.SlopeNormalized || kind == Kind::SlopeNormalized;
            read.SlopeDegrees = read.SlopeDegrees || kind == Kind::SlopeDegrees;
            read.HeightMeters = read.HeightMeters || kind == Kind::HeightMeters;
            read.LatitudeDegrees = read.LatitudeDegrees || kind == Kind::LatitudeDegrees;
            read.Noise = read.Noise || kind == Kind::Noise;
        }
    }
    return read;
}

// A planet texel's measurements against the local up `dir = position / |position|`.
// `position` is planet-local, in meters; `normal` is the unit surface normal. Height is
// meters above the reference radius. Latitude is about the planet-local +Y axis.
// A measurement that `measured` leaves out stays 0; each other one has the same bits as with all.
inline TerrainRuleSample MakePlanetRuleSample(const Mathematics::WorldPosition& position,
                                              const Mathematics::Vector3& normal, float64 referenceRadius,
                                              const TerrainRuleMeasurements& measured)
{
    const float64 horizontal = std::sqrt(position.X * position.X + position.Z * position.Z);
    const float64 radius = std::sqrt(horizontal * horizontal + position.Y * position.Y);
    TerrainRuleSample sample{};
    if (!(radius > 0.0))
        return sample;

    if (measured.SlopeNormalized || measured.SlopeDegrees)
    {
        const float32 upX = static_cast<float32>(position.X / radius);
        const float32 upY = static_cast<float32>(position.Y / radius);
        const float32 upZ = static_cast<float32>(position.Z / radius);
        const float32 cosine = std::clamp(normal.x * upX + normal.y * upY + normal.z * upZ, -1.0f, 1.0f);
        if (measured.SlopeNormalized)
            sample.SlopeNormalized = Math::Clamp01(1.0f - cosine);
        // acos(c) as Atan2(sin, c) in float64, the same bits on every platform.
        if (measured.SlopeDegrees)
        {
            const float64 c = std::max(cosine, 0.0f);
            sample.SlopeDegrees =
                static_cast<float32>(Math::Atan2(std::sqrt((1.0 - c) * (1.0 + c)), c)) * kDegreesPerRadian;
        }
    }
    if (measured.HeightMeters)
        sample.HeightMeters = static_cast<float32>(radius - referenceRadius);
    // Atan2 in float64 keeps full resolution near the poles, where asin of |up.y| does not.
    if (measured.LatitudeDegrees)
        sample.LatitudeDegrees =
            static_cast<float32>(Math::Atan2(std::abs(position.Y), horizontal)) * kDegreesPerRadian;
    return sample;
}

// The condition's own measurement, in the unit its kind names. Noise is absent
// here because it is the one kind that needs a field sampled at (X, Z) rather
// than a value the texel already carries.
inline float32 TerrainRuleConditionValue(Components::TerrainRuleConditionKind kind,
                                         const TerrainRuleSample& sample)
{
    using Kind = Components::TerrainRuleConditionKind;
    switch (kind)
    {
    case Kind::SlopeNormalized:
        return sample.SlopeNormalized;
    case Kind::SlopeDegrees:
        return sample.SlopeDegrees;
    case Kind::HeightMeters:
        return sample.HeightMeters;
    case Kind::LatitudeDegrees:
        return sample.LatitudeDegrees;
    case Kind::Noise:
        break;
    }
    return 0.0f;
}

// Ramp shape across an already-clamped [0, 1] edge parameter.
inline float32 TerrainRuleCurve(Components::TerrainRuleFalloffCurve curve, float32 t)
{
    if (curve == Components::TerrainRuleFalloffCurve::Smoothstep)
        return t * t * (3.0f - 2.0f * t);
    return t;
}

// Weight [0, 1] for one condition given its measured value: 1 inside [Min, Max], then a ramp of
// width Feather down to 0; Feather 0 is a hard edge. A band with Min == Max is a symmetric peak,
// and a band with Min > Max has the two ramps and no plateau.
inline float32 TerrainRuleConditionWeightForValue(const Components::TerrainRuleCondition& condition,
                                                  float32 value)
{
    if (value >= condition.Min && value <= condition.Max)
        return 1.0f;
    if (condition.Feather <= 0.0f)
        return 0.0f;

    const float32 distance = (value < condition.Min) ? (condition.Min - value)
                                                     : (value - condition.Max);
    const float32 t = Math::Clamp01(1.0f - distance / condition.Feather);
    return TerrainRuleCurve(condition.FalloffCurve, t);
}

// Weight [0, 1] for one rule row: its conditions ANDed by multiplication, times
// the row's strength. A row with no conditions is unconditional.
//
// `noiseSampler` is invoked as `noise(worldX, worldZ, frequency, seed)` and only
// for Kind::Noise. It is a parameter rather than a call into the terrain noise
// basis so this header stays free of it — and so a test can drive a rule with a
// field whose value at a point is known by construction.
template <typename NoiseSampler>
float32 EvaluateTerrainSurfaceRuleWeight(const Components::TerrainSurfaceRule& rule,
                                         const TerrainRuleSample& sample,
                                         NoiseSampler&& noiseSampler)
{
    float32 weight = rule.Strength;
    const uint32 conditionCount =
        std::min<uint32>(rule.ConditionCount, Components::kMaxTerrainRuleConditions);

    for (uint32 i = 0; i < conditionCount && weight > 0.0f; ++i)
    {
        const Components::TerrainRuleCondition& condition = rule.Conditions[i];
        const float32 value =
            (condition.Kind == Components::TerrainRuleConditionKind::Noise)
                ? noiseSampler(sample.WorldX, sample.WorldZ, condition.NoiseFrequency,
                               condition.NoiseSeed)
                : TerrainRuleConditionValue(condition.Kind, sample);
        weight *= TerrainRuleConditionWeightForValue(condition, value);
    }

    return Math::Clamp01(weight);
}

// ---- Border width -------------------------------------------------------------
// A row's weight at a texel is the mean of its condition weight over the samples within half the
// border width. A step in a condition then changes the weight by at most 1 / (2r + 1) a sample.

// The width in meters over which a row's border spreads, at every sample spacing.
inline constexpr float32 kSurfaceRuleBorderWidthMeters = 2.0f;

// The largest box radius: 2^24, past every lattice (at most 2^20 samples on an axis); 2r + 1 stays an int32.
inline constexpr float32 kSurfaceRuleBorderRadiusBound = 16777216.0f;

// Samples the box reaches past its texel along an axis of `spacingMeters`: 0 where one sample
// is already half the border width or more.
inline uint32 SurfaceRuleBorderRadius(float32 spacingMeters)
{
    if (!(spacingMeters > 0.0f))
        return 0u;
    const float32 reach = std::floor(kSurfaceRuleBorderWidthMeters / (2.0f * spacingMeters));
    return static_cast<uint32>(std::clamp(reach, 0.0f, kSurfaceRuleBorderRadiusBound));
}

// The box radius at index `index` of an axis whose last index is `last`: `radius`, shrunk so that
// the box stays inside the axis. Two tiles that share an edge column then both take the shared
// sample alone there, and the box stays symmetric, so a linear ramp keeps its place.
inline int32 SurfaceRuleBoxRadiusAt(int32 index, int32 last, int32 radius)
{
    return std::min({radius, index, last - index});
}

// A condition weight in [0, 1] as the integer the box sums: 20 fractional bits. Integer sums are
// exact in any order, so a box gives the same bytes on the CPU and the GPU and on both faces of a
// planet's cube edge, where the neighbor face walks the same samples in another order.
inline constexpr float32 kSurfaceRuleBoxWeightScale = 1048576.0f;

// The value of the high word of a box sum held as two 32-bit words: 2^32.
inline constexpr float32 kSurfaceRuleBoxHighWordScale = 4294967296.0f;

inline uint32 SurfaceRuleBoxWeightBits(float32 weight)
{
    return static_cast<uint32>(Math::Clamp01(weight) * kSurfaceRuleBoxWeightScale + 0.5f);
}

// The mean of a box of (2 reachX + 1) x (2 reachZ + 1) weights whose SurfaceRuleBoxWeightBits sum to
// `bitsSum`. The GPU kernel holds the sum as two 32-bit words and computes the same expression.
inline float32 SurfaceRuleBoxMean(uint64 bitsSum, int32 reachX, int32 reachZ)
{
    const float32 high = static_cast<float32>(static_cast<uint32>(bitsSum >> 32u));
    const float32 low = static_cast<float32>(static_cast<uint32>(bitsSum));
    const float32 count = static_cast<float32>(2 * reachX + 1) * static_cast<float32>(2 * reachZ + 1);
    return (high * kSurfaceRuleBoxHighWordScale + low) / (count * kSurfaceRuleBoxWeightScale);
}

} // namespace GameEngine::TerrainECS
