#include "Wind/WindSettings.h"

#include "Mathematics/Angle.h"
#include "Mathematics/Transcendental.h"

namespace GameEngine::Wind
{

Mathematics::Vector2 WindLayer::Velocity() const
{
    const Math::SinAndCos direction = Math::SinCos(Mathematics::ToRadians(BlowsTowardDegrees));
    return Mathematics::Vector2(direction.Cos * SpeedMetersPerSecond, direction.Sin * SpeedMetersPerSecond);
}

Mathematics::Vector3 WindSettings::GroundVelocity() const
{
    const auto velocity = WindLayer{0.0f, BlowsTowardDegrees, SpeedMetersPerSecond}.Velocity();
    return Mathematics::Vector3(velocity.x, VerticalSpeed, velocity.y);
}

} // namespace GameEngine::Wind
