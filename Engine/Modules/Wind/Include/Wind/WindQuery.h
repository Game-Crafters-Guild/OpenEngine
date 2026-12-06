#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"
#include "Wind/WindFrame.h"
#include "Wind/WindSettings.h"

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

/// The wind of a scene at any point, as one frame sees it: the one read every CPU reader of wind
/// takes. A copy does not change, so any thread reads a copy without a lock.
class WindQuery
{
public:
    /// The default wind on a flat world, before any gust has moved.
    WindQuery() = default;
    /// The wind `settings` in `frame`, after the air has moved `travelMeters` (world X and Z) since
    /// the clock started. `settings.GustSizeMeters` is above 0. The layers are put in order of
    /// height here.
    WindQuery(const WindSettings& settings, const WindFrame& frame, const Mathematics::Vector3F64& travelMeters);

    /// The steady wind at `point`: the scene wind at the point's height, no gust.
    WindSample SampleMean(const Mathematics::WorldPosition& point) const;
    /// The wind at `point` now: the steady wind times a gust factor between 1 - Gustiness and
    /// 1 + Gustiness. The factor averages 1 over the ground, so SampleMean is the mean of SampleNow.
    Mathematics::Vector3 SampleNow(const Mathematics::WorldPosition& point) const;

    const WindSettings& Settings() const { return m_Settings; }
    const WindFrame& Frame() const { return m_Frame; }

private:
    WindSettings m_Settings;
    WindFrame m_Frame;
    Mathematics::Vector3F64 m_TravelMeters;
};

static_assert(std::is_trivially_copyable_v<WindQuery>);

} // namespace GameEngine::Wind
