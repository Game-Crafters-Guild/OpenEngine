#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

#include <type_traits>

namespace GameEngine::Wind
{

/// The local axes of the wind at a point. A direction of 0 degrees is East and the angle grows toward
/// North. On a flat world East is +X, North +Z and Up +Y. On a planet Up points away from the center,
/// East runs around the planet's axis (world +Y) and North toward the axis's top pole; East and North
/// have the length sin(angle between Up and the axis), so the wind fades to 0 at the poles.
struct WindLocalAxes
{
    Mathematics::Vector3 East{1.0f, 0.0f, 0.0f};
    Mathematics::Vector3 North{0.0f, 0.0f, 1.0f};
    Mathematics::Vector3 Up{0.0f, 1.0f, 0.0f};
    /// Height in meters: world Y on a flat world, the distance above the radius on a planet.
    float32 HeightMeters = 0.0f;
};

/// Where the wind is defined: a flat world, or the surface of one planet.
class WindFrame
{
public:
    /// A flat world.
    WindFrame() = default;
    /// The surface of the planet centered at `center` of `radiusMeters`.
    static WindFrame Planet(const Mathematics::WorldPosition& center, float64 radiusMeters);

    bool IsPlanet() const { return m_IsPlanet; }
    /// Planet parameters for readers that evaluate the same local axes outside the CPU query.
    const Mathematics::WorldPosition& PlanetCenter() const { return m_PlanetCenter; }
    float64 PlanetRadiusMeters() const { return m_PlanetRadiusMeters; }
    WindLocalAxes AxesAt(const Mathematics::WorldPosition& point) const;

private:
    Mathematics::WorldPosition m_PlanetCenter;
    float64 m_PlanetRadiusMeters = 0.0;
    bool m_IsPlanet = false;
};

static_assert(std::is_trivially_copyable_v<WindFrame>);

} // namespace GameEngine::Wind
