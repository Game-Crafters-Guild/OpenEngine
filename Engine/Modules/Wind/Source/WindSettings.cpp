#include "Wind/WindSettings.h"

#include "Mathematics/Angle.h"
#include "Mathematics/Transcendental.h"

namespace GameEngine::Wind
{

Mathematics::Vector3 WindSettings::GroundVelocity() const
{
    const Math::SinAndCos direction = Math::SinCos(Mathematics::ToRadians(BlowsTowardDegrees));
    return Mathematics::Vector3(direction.Cos * SpeedMetersPerSecond, 0.0f, direction.Sin * SpeedMetersPerSecond);
}

} // namespace GameEngine::Wind
