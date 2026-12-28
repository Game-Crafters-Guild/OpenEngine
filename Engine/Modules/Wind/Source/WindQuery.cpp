#include "Wind/WindQuery.h"

#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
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

} // namespace

std::array<WindLayer, kMaxWindLayers + 1> WindQuery::HeightProfile() const
{
    std::array<WindLayer, kMaxWindLayers + 1> knots{};
    const auto layersEnd = m_Settings.Layers.begin() + m_Settings.LayerCount;
    const auto firstAtOrAboveZero = std::find_if(m_Settings.Layers.begin(), layersEnd,
                                                 [](const WindLayer& layer) { return layer.HeightMeters >= 0.0f; });
    auto next = std::copy(m_Settings.Layers.begin(), firstAtOrAboveZero, knots.begin());
    *next++ = WindLayer{0.0f, m_Settings.BlowsTowardDegrees, m_Settings.SpeedMetersPerSecond, m_Settings.VerticalSpeed};
    std::copy(firstAtOrAboveZero, layersEnd, next);
    return knots;
}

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
    // At most four knots. Insertion preserves ties without a temporary heap buffer.
    for (uint32 i = 1; i < m_Settings.LayerCount; ++i)
    {
        for (uint32 j = i; j > 0 && m_Settings.Layers[j].HeightMeters < m_Settings.Layers[j - 1].HeightMeters; --j)
            std::swap(m_Settings.Layers[j], m_Settings.Layers[j - 1]);
    }
}

WindSample WindQuery::SampleMeanAtHeight(float32 heightMeters) const
{
    const auto profile = HeightProfile();
    uint32 index = 0;
    while (index < m_Settings.LayerCount && heightMeters >= profile[index + 1].HeightMeters)
        ++index;
    const WindLayer& low = profile[index];
    Mathematics::Vector2 local = low.Velocity();
    float32 vertical = low.VerticalSpeed;
    if (index < m_Settings.LayerCount && heightMeters > low.HeightMeters)
    {
        const WindLayer& high = profile[index + 1];
        const float32 blend = (heightMeters - low.HeightMeters) / (high.HeightMeters - low.HeightMeters);
        local = Mathematics::Lerp(local, high.Velocity(), blend);
        vertical += (high.VerticalSpeed - vertical) * blend;
    }
    return WindSample{Mathematics::Vector3(local.x, vertical, local.y), m_Settings.Gustiness};
}

WindSample WindQuery::SampleMean(const Mathematics::WorldPosition& point) const
{
    const WindLocalAxes axes = m_Frame.AxesAt(point);
    const WindSample local = SampleMeanAtHeight(axes.HeightMeters);
    return WindSample{
        axes.East * local.Velocity.x + axes.Up * local.Velocity.y + axes.North * local.Velocity.z,
        local.Gustiness};
}

Mathematics::Vector2 WindQuery::GustTravel() const
{
    const float64 gustSize = m_Settings.GustSizeMeters;
    return Mathematics::Vector2(static_cast<float32>(m_TravelMeters.X / gustSize),
                                static_cast<float32>(m_TravelMeters.Z / gustSize));
}

Mathematics::Vector3 WindQuery::SampleNow(const Mathematics::WorldPosition& point) const
{
    return SampleMean(point).Velocity * GustFactor(point);
}

float32 WindQuery::GustFactor(const Mathematics::WorldPosition& point) const
{
    if (m_Settings.Gustiness == 0.0f)
        return 1.0f;
    // The gust domain is the ground plane, world X and Z, in gust sizes.
    const float64 gustSize = m_Settings.GustSizeMeters;
    const Mathematics::Vector2 ground(static_cast<float32>(point.X / gustSize), static_cast<float32>(point.Z / gustSize));
    const float32 strength = WindGustStrength(ground, GustTravel(), m_Settings.GustSeed);
    const float32 gust = std::clamp((strength - kMeanStrength) / kStrengthHalfRange, -1.0f, 1.0f);
    return 1.0f + m_Settings.Gustiness * gust;
}

} // namespace GameEngine::Wind
