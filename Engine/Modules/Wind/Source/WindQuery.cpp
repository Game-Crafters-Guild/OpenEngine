#include "Wind/WindQuery.h"

#include "Mathematics/Angle.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Transcendental.h"
#include "Mathematics/Vector2.h"
#include "Noise/Gradient/SimplexNoise2D.h"
#include "WindGust.h"

#include <algorithm>
#include <array>
#include <cassert>

namespace GameEngine::Wind
{

namespace
{

// The seed as an offset in the noise domain: seed 0 is no offset.
Mathematics::Vector2 SeedOffset(float32 seed)
{
    return Mathematics::Vector2(seed * 31.7f, seed * -17.3f);
}

// The wind of a direction and a speed in the local frame: X east, Y north, meters per second.
Mathematics::Vector2 LocalVelocity(float32 blowsTowardDegrees, float32 speedMetersPerSecond)
{
    const Math::SinAndCos direction = Math::SinCos(Mathematics::ToRadians(blowsTowardDegrees));
    return Mathematics::Vector2(direction.Cos * speedMetersPerSecond, direction.Sin * speedMetersPerSecond);
}

// The wind at `heightMeters`, X east and Y north. The settings' own fields are the wind at height 0 and
// each layer is the wind at its height: blended between neighbor heights, held below the lowest and above
// the highest. A layer at height 0 holds at 0 and above.
Mathematics::Vector2 LocalVelocityAt(const WindSettings& settings, float32 heightMeters)
{
    // The layers are sorted by height (the constructor). Height 0 goes after the layers below 0, so a layer at 0 holds above 0.
    std::array<WindLayer, kMaxWindLayers + 1> knots{};
    const auto layersEnd = settings.Layers.begin() + settings.LayerCount;
    const auto firstAtOrAboveZero = std::find_if(settings.Layers.begin(), layersEnd,
                                             [](const WindLayer& layer) { return layer.HeightMeters >= 0.0f; });
    auto next = std::copy(settings.Layers.begin(), firstAtOrAboveZero, knots.begin());
    *next++ = WindLayer{0.0f, settings.BlowsTowardDegrees, settings.SpeedMetersPerSecond};
    std::copy(firstAtOrAboveZero, layersEnd, next);
    const uint32 knotCount = settings.LayerCount + 1;

    if (heightMeters < knots[0].HeightMeters)
        return LocalVelocity(knots[0].BlowsTowardDegrees, knots[0].SpeedMetersPerSecond);
    for (uint32 index = 1; index < knotCount; ++index)
    {
        const WindLayer& high = knots[index];
        if (heightMeters >= high.HeightMeters)
            continue;
        const WindLayer& low = knots[index - 1];
        const float32 blend = (heightMeters - low.HeightMeters) / (high.HeightMeters - low.HeightMeters);
        return Mathematics::Lerp(LocalVelocity(low.BlowsTowardDegrees, low.SpeedMetersPerSecond),
                                 LocalVelocity(high.BlowsTowardDegrees, high.SpeedMetersPerSecond), blend);
    }
    const WindLayer& top = knots[knotCount - 1];
    return LocalVelocity(top.BlowsTowardDegrees, top.SpeedMetersPerSecond);
}

} // namespace

float32 BroadGusts(Mathematics::Vector2 point, float32 seed)
{
    point = point + SeedOffset(seed);
    float32 sum = 0.0f;
    float32 amplitude = 0.5f;
    for (int32 octave = 0; octave < kBroadOctaves; ++octave)
    {
        sum += amplitude * Noise::SimplexNoise2D(point.x, point.y);
        point = Mathematics::Vector2(kOctaveCosine * point.x - kOctaveSine * point.y,
                                     kOctaveSine * point.x + kOctaveCosine * point.y);
        amplitude *= 0.5f;
    }
    return sum * 0.5f + 0.5f;
}

float32 WindGustStrength(const Mathematics::Vector2& point, const Mathematics::Vector2& travel, float32 seed)
{
    const float32 broad = BroadGusts(point - travel, seed);
    const Mathematics::Vector2 detailPoint =
        point * kDetailFrequency - travel * kDetailTravel + kDetailShift + SeedOffset(seed);
    const float32 detail = Noise::SimplexNoise2D(detailPoint.x, detailPoint.y);
    return Math::Clamp01(kStrengthFloor + broad * kBroadWeight + detail * kDetailWeight);
}

WindQuery::WindQuery(const WindSettings& settings, const WindFrame& frame, const Mathematics::Vector3F64& travelMeters)
    : m_Settings(settings), m_Frame(frame), m_TravelMeters(travelMeters)
{
    assert(m_Settings.GustSizeMeters > 0.0f);
    m_Settings.LayerCount = std::min(m_Settings.LayerCount, kMaxWindLayers);
    std::stable_sort(m_Settings.Layers.begin(), m_Settings.Layers.begin() + m_Settings.LayerCount,
                     [](const WindLayer& a, const WindLayer& b) { return a.HeightMeters < b.HeightMeters; });
}

WindSample WindQuery::SampleMean(const Mathematics::WorldPosition& point) const
{
    const WindLocalAxes axes = m_Frame.AxesAt(point);
    const Mathematics::Vector2 local = LocalVelocityAt(m_Settings, axes.HeightMeters);
    return WindSample{axes.East * local.x + axes.North * local.y, m_Settings.Gustiness};
}

Mathematics::Vector3 WindQuery::SampleNow(const Mathematics::WorldPosition& point) const
{
    const WindSample mean = SampleMean(point);
    // The gust domain is the ground plane, world X and Z, in gust sizes.
    const float64 gustSize = m_Settings.GustSizeMeters;
    const Mathematics::Vector2 travel(static_cast<float32>(m_TravelMeters.X / gustSize),
                                      static_cast<float32>(m_TravelMeters.Z / gustSize));
    const Mathematics::Vector2 ground(static_cast<float32>(point.X / gustSize), static_cast<float32>(point.Z / gustSize));
    const float32 strength = WindGustStrength(ground, travel, m_Settings.GustSeed);
    const float32 gust = std::clamp((strength - kMeanStrength) / kStrengthHalfRange, -1.0f, 1.0f);
    return mean.Velocity * (1.0f + mean.Gustiness * gust);
}

} // namespace GameEngine::Wind
