#pragma once

#include "Mathematics/Interpolation.h"
#include "Types/Color.h"
#include "Types/Types.h"

#include <algorithm>
#include <cmath>

namespace GameEngine {
namespace Components {

/// Linear RGB values at the four day keys: midnight, dawn, midday and sunset. The hours are SkyEnvironment::DayKeyTimesHours (0, 6, 12 and 18 by default).
struct SkyVec3DayKeys {
    float32 Midnight[3];
    float32 Dawn[3];
    float32 Midday[3];
    float32 Sunset[3];
};

/// One value at each of the four day keys: midnight, dawn, midday and sunset.
struct SkyScalarDayKeys {
    float32 Midnight;
    float32 Dawn;
    float32 Midday;
    float32 Sunset;
};

/// Piecewise-linear day curve through the four `keyTimesHours` stops (midnight, dawn, midday,
/// sunset), wrapping across the 24-hour boundary.
inline float32 SampleSkyScalarKeyframeCurve(float32 timeOfDayHours,
                                            const SkyScalarDayKeys& keyTimesHours,
                                            float32 midnight,
                                            float32 dawn,
                                            float32 midday,
                                            float32 sunset)
{
    constexpr float32 kDayHours = 24.0f;
    constexpr float32 kEpsilon = 1e-4f;

    float32 hour = std::fmod(timeOfDayHours, kDayHours);
    if (hour < 0.0f)
        hour += kDayHours;

    // Keep a strict ordering so each interpolation segment stays non-degenerate.
    const float32 tMidnight = std::clamp(keyTimesHours.Midnight, 0.0f, kDayHours - kEpsilon);
    const float32 tDawn = std::max(std::clamp(keyTimesHours.Dawn, 0.0f, kDayHours - kEpsilon), tMidnight + kEpsilon);
    const float32 tMidday = std::max(std::clamp(keyTimesHours.Midday, 0.0f, kDayHours - kEpsilon), tDawn + kEpsilon);
    const float32 sunsetFloor = std::min(tMidday + kEpsilon, kDayHours - kEpsilon);
    const float32 tSunset = std::clamp(keyTimesHours.Sunset, sunsetFloor, kDayHours - kEpsilon);

    if (hour >= tMidnight && hour < tDawn)
        return Math::Lerp(midnight, dawn, (hour - tMidnight) / std::max(kEpsilon, tDawn - tMidnight));
    if (hour >= tDawn && hour < tMidday)
        return Math::Lerp(dawn, midday, (hour - tDawn) / std::max(kEpsilon, tMidday - tDawn));
    if (hour >= tMidday && hour < tSunset)
        return Math::Lerp(midday, sunset, (hour - tMidday) / std::max(kEpsilon, tSunset - tMidday));

    const float32 wrappedHour = (hour < tMidnight) ? (hour + kDayHours) : hour;
    const float32 wrapEnd = tMidnight + kDayHours;
    const float32 weight = Math::Clamp01((wrappedHour - tSunset) / std::max(kEpsilon, wrapEnd - tSunset));
    return Math::Lerp(sunset, midnight, weight);
}

/// Piecewise-linear linear-RGB day curve through the four `keyTimesHours` stops.
inline ColorLinear SampleSkyColorKeyframeCurve(float32 timeOfDayHours,
                                               const SkyScalarDayKeys& keyTimesHours,
                                               const SkyVec3DayKeys& keys)
{
    return ColorLinear(
        SampleSkyScalarKeyframeCurve(timeOfDayHours, keyTimesHours, keys.Midnight[0], keys.Dawn[0], keys.Midday[0],
                                     keys.Sunset[0]),
        SampleSkyScalarKeyframeCurve(timeOfDayHours, keyTimesHours, keys.Midnight[1], keys.Dawn[1], keys.Midday[1],
                                     keys.Sunset[1]),
        SampleSkyScalarKeyframeCurve(timeOfDayHours, keyTimesHours, keys.Midnight[2], keys.Dawn[2], keys.Midday[2],
                                     keys.Sunset[2]));
}

} // namespace Components
} // namespace GameEngine
