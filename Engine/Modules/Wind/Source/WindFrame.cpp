#include "Wind/WindFrame.h"

#include "Mathematics/Vector3F64.h"

namespace GameEngine::Wind
{

namespace
{

// The planet's axis: world +Y. A planet's sphere does not turn with its entity.
constexpr Mathematics::Vector3F64 kPlanetAxis{0.0, 1.0, 0.0};

} // namespace

WindFrame WindFrame::Planet(const Mathematics::WorldPosition& center, float64 radiusMeters)
{
    WindFrame frame;
    frame.m_PlanetCenter = center;
    frame.m_PlanetRadiusMeters = radiusMeters;
    frame.m_IsPlanet = true;
    return frame;
}

WindLocalAxes WindFrame::AxesAt(const Mathematics::WorldPosition& point) const
{
    WindLocalAxes axes;
    if (!m_IsPlanet)
    {
        axes.HeightMeters = static_cast<float32>(point.Y);
        return axes;
    }

    const Mathematics::Vector3F64 fromCenter = point.ExactOffsetFrom(m_PlanetCenter);
    const float64 distance = fromCenter.Length();
    axes.HeightMeters = static_cast<float32>(distance - m_PlanetRadiusMeters);
    if (distance <= 0.0)
    {
        // The center has no up and no east: no wind there.
        axes.East = Mathematics::Vector3();
        axes.North = Mathematics::Vector3();
        axes.Up = Mathematics::Vector3();
        return axes;
    }

    // Cross(up, axis) is East with the length sin(angle between up and the axis); Cross(east, up) is
    // North with the same length, so the handedness is the flat world's (Cross(+X, +Y) is +Z).
    const Mathematics::Vector3F64 up = fromCenter / distance;
    const Mathematics::Vector3F64 east = Mathematics::Vector3F64::Cross(up, kPlanetAxis);
    const Mathematics::Vector3F64 north = Mathematics::Vector3F64::Cross(east, up);
    axes.Up = static_cast<Mathematics::Vector3>(up);
    axes.East = static_cast<Mathematics::Vector3>(east);
    axes.North = static_cast<Mathematics::Vector3>(north);
    return axes;
}

} // namespace GameEngine::Wind
