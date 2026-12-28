#pragma once

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"
#include "Wind/WindFrame.h"
#include "Wind/WindSettings.h"

#include <array>
#include <type_traits>

namespace GameEngine::Wind
{

/// The steady wind at a point.
struct WindSample
{
    /// Meters per second in world axes.
    Mathematics::Vector3 Velocity;
    /// 0 to 1: the share of the speed that rises and falls there.
    float32 Gustiness = 0.0f;
};

/// One wind profile, including its height layers and accumulated gust travel.
class WindQuery
{
public:
    /// Calm air on a flat world.
    WindQuery() = default;
    /// The wind `settings` in `frame`, after the air has moved `travelMeters` (world X and Z) since
    /// the clock started. `settings.GustSizeMeters` is above 0. The layers are put in order of
    /// height here.
    WindQuery(const WindSettings& settings, const WindFrame& frame, const Mathematics::Vector3F64& travelMeters);

    /// The steady wind at `point`: the scene wind at the point's height, no gust.
    WindSample SampleMean(const Mathematics::WorldPosition& point) const;
    /// The steady wind at `heightMeters` in local East, Up and North meters per second, no gust.
    WindSample SampleMeanAtHeight(float32 heightMeters) const;
    /// The wind at `point` now: the steady wind times a gust factor between 1 - Gustiness and
    /// 1 + Gustiness. The factor averages 1 over the ground, so SampleMean is the mean of SampleNow.
    Mathematics::Vector3 SampleNow(const Mathematics::WorldPosition& point) const;

    /// Multiply the steady velocity by this factor after determining shelter from the steady wind.
    float32 GustFactor(const Mathematics::WorldPosition& point) const;

    /// The first LayerCount + 1 entries are the height-ordered layers including ground wind.
    /// An authored layer at zero follows the ground entry and takes over at that height.
    std::array<WindLayer, kMaxWindLayers + 1> HeightProfile() const;

    /// Accumulated travel in gust sizes on world X and Z, including earlier wind directions.
    Mathematics::Vector2 GustTravel() const;

    const WindSettings& Settings() const { return m_Settings; }
    const WindFrame& Frame() const { return m_Frame; }

private:
    WindSettings m_Settings;
    WindFrame m_Frame;
    Mathematics::Vector3F64 m_TravelMeters;
};

static_assert(std::is_trivially_copyable_v<WindQuery>);

} // namespace GameEngine::Wind
