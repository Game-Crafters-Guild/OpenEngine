#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"

namespace GameEngine {
namespace Mathematics {

/// A ray in world space with an exact origin: the form of `Ray3D` for a large world.
/// A caller that holds a `Ray3D` writes `WorldRay{WorldPosition::FromVector3(ray.origin), ray.direction}`;
/// the origin widens exactly.
struct WorldRay
{
    /// The start of the ray: an exact world position in meters.
    WorldPosition Origin;
    /// The direction in world axes. Give it length 1: a distance along the ray is in units of its length.
    Vector3 Direction{0.0f, 0.0f, 1.0f};
};

} // namespace Mathematics
} // namespace GameEngine
