#include "SpinnerSystem.h"

#include "Mathematics/Angle.h"

using namespace GameEngine;

void SpinnerSystem::ForEach(const Spinner& spinner, Components::Transform& transform, float fixedSeconds)
{
    const float angle = Mathematics::ToRadians(spinner.DegreesPerSecond * fixedSeconds);
    const Mathematics::Quaternion turn = Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, angle);
    transform = Components::Transform::FromTRS(transform.Position, (turn * transform.GetRotation()).Normalized(),
                                               transform.GetScale());
}
