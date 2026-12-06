#pragma once

#include "Mathematics/Types.h"
#include "Mathematics/WorldPosition.h"

#include <cassert>
#include <cmath>

namespace GameEngine {
namespace Mathematics {

// Generic 3D ray type shared across editor, physics, picking, etc.
// Uses the canonical Mathematics::Vector3 type for origin/direction.
struct Ray3D
{
	Vector3 origin{0.0f, 0.0f, 0.0f};
	Vector3 direction{0.0f, 0.0f, 1.0f};
};

// -----------------------------------------------------------------------------
// Ray helpers
// -----------------------------------------------------------------------------

// Evaluate a point along the ray at parameter t: P(t) = origin + t * direction.
// This is a small, header-only helper so it can be used freely in hot paths
// (e.g., picking, gizmos) without pulling in additional dependencies.
inline Vector3 RayPointAt(const Ray3D& ray, float t)
{
	return Vector3(
		Math::MulAdd(ray.direction.x, t, ray.origin.x),
		Math::MulAdd(ray.direction.y, t, ray.origin.y),
		Math::MulAdd(ray.direction.z, t, ray.origin.z));
}

// Intersect a ray with an infinite plane defined by a point on the plane and a
// (not necessarily normalised) plane normal. Returns false when the ray is
// nearly parallel to the plane; otherwise writes out the parametric distance
// along the ray and the corresponding world-space point.
//
// The caller remains responsible for clamping t (e.g., discarding t <= 0 when
// used for camera picking) or for enforcing any finite bounds on the plane.
inline bool IntersectRayPlane(const Ray3D& ray,
	                          const Vector3& planePoint,
	                          const Vector3& planeNormal,
	                          float& outT,
	                          Vector3& outPoint)
{
	// Dot(planeNormal, ray.direction)
	const float denom = Vector3::Dot(planeNormal, ray.direction);
	if (denom > -1.0e-4f && denom < 1.0e-4f)
	{
		return false; // Ray nearly parallel to plane.
	}

	// Signed distance from ray origin to plane along plane normal.
	Vector3 w0(
		ray.origin.x - planePoint.x,
		ray.origin.y - planePoint.y,
		ray.origin.z - planePoint.z);
	const float num = -Vector3::Dot(planeNormal, w0);
	const float t   = num / denom;

	outT     = t;
	outPoint = RayPointAt(ray, t);
	return true;
}

/// The ray through a point of a picture that a reverse-Z projection drew: clip depth 1 is the
/// near plane and 0 the far plane, and the top edge of the picture is clip +Y (the engine's
/// negative viewport height). `point` is measured from the picture's top-left corner with +Y
/// down, in the units of `pictureSize`, which must be above 0 on both axes.
/// `inverseViewProjection` maps clip space into the space of the ray. The origin is on the near
/// plane and the direction has length 1, for a perspective and an orthographic projection.
inline Ray3D MakePictureRay(const Matrix4x4& inverseViewProjection, const Vector2& point, const Vector2& pictureSize)
{
	assert(pictureSize.x > 0.0f && pictureSize.y > 0.0f && "MakePictureRay needs a picture of some size");
	const float clipX = 2.0f * point.x / pictureSize.x - 1.0f;
	const float clipY = 1.0f - 2.0f * point.y / pictureSize.y;
	const Vector4 nearPoint = inverseViewProjection.Transform(Vector4(clipX, clipY, 1.0f, 1.0f));
	const Vector4 farPoint = inverseViewProjection.Transform(Vector4(clipX, clipY, 0.0f, 1.0f));
	const Vector3 origin(nearPoint.x / nearPoint.w, nearPoint.y / nearPoint.w, nearPoint.z / nearPoint.w);
	const Vector3 end(farPoint.x / farPoint.w, farPoint.y / farPoint.w, farPoint.z / farPoint.w);

	Ray3D ray;
	ray.origin = origin;
	ray.direction = (end - origin).NormalizeOrZero();
	return ray;
}

/// The unit direction of a ray cast that takes a direction of any length. False, with nothing written, for a NaN or
/// infinite component of `origin` or `direction`, a direction that Vector3::NormalizeOrZero cannot normalize (shorter
/// than about 1e-19 or longer than about 1.8e19), or a `maxDistance` that is zero, negative, NaN or infinite.
inline bool TryNormalizeRayCast(const WorldPosition& origin, const Vector3& direction, float maxDistance,
                                Vector3& outUnitDirection)
{
	const Vector3 unitDirection = direction.NormalizeOrZero();
	const bool originFinite = std::isfinite(origin.X) && std::isfinite(origin.Y) && std::isfinite(origin.Z);
	if (!originFinite || !(unitDirection.LengthSquared() > 0.0f) || !std::isfinite(maxDistance) ||
	    !(maxDistance > 0.0f))
		return false;
	outUnitDirection = unitDirection;
	return true;
}

} // namespace Mathematics
} // namespace GameEngine
