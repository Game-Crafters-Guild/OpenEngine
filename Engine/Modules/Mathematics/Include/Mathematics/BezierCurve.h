#pragma once

#include "Mathematics/Geometry.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"

#include <cmath>
#include <optional>
#include <vector>

namespace GameEngine::Math
{

using Mathematics::Vector2;
using Mathematics::Vector3;

// Evaluate a point on a cubic bezier curve at parameter t in [0,1].
inline Vector2 CubicBezier(Vector2 p0, Vector2 p1, Vector2 p2, Vector2 p3, float t)
{
    float u = 1.0f - t;
    float u2 = u * u;
    float u3 = u2 * u;
    float t2 = t * t;
    float t3 = t2 * t;
    return p0 * u3 + p1 * (3.0f * u2 * t) + p2 * (3.0f * u * t2) + p3 * t3;
}

inline Vector3 CubicBezier(Vector3 p0, Vector3 p1, Vector3 p2, Vector3 p3, float t)
{
    float u = 1.0f - t;
    float u2 = u * u;
    float u3 = u2 * u;
    float t2 = t * t;
    float t3 = t2 * t;
    return p0 * u3 + p1 * (3.0f * u2 * t) + p2 * (3.0f * u * t2) + p3 * t3;
}

inline void SubdivideCubicBezier(Vector2 p0, Vector2 p1, Vector2 p2, Vector2 p3,
                                 std::vector<Vector2>& outPoints, int segments = 32)
{
    outPoints.reserve(outPoints.size() + static_cast<size_t>(segments) + 1);
    for (int i = 0; i <= segments; ++i)
    {
        float t = static_cast<float>(i) / static_cast<float>(segments);
        outPoints.push_back(CubicBezier(p0, p1, p2, p3, t));
    }
}

// Tangent (first derivative) of a cubic Bezier curve at parameter t.
inline Vector3 CubicBezierTangent(Vector3 p0, Vector3 p1, Vector3 p2, Vector3 p3, float t)
{
    float u = 1.0f - t;
    float u2 = u * u;
    float t2 = t * t;
    return (p1 - p0) * (3.0f * u2) + (p2 - p1) * (6.0f * u * t) + (p3 - p2) * (3.0f * t2);
}

/// Unit tangent of a cubic Bezier curve at @p t in [0, 1], also where the first derivative is zero.
/// A zero derivative takes the first non-zero De Casteljau sub-curve leg at @p t.
/// Returns std::nullopt when all four points coincide or an input is not finite.
inline std::optional<Vector3> CubicBezierDirection(Vector3 p0, Vector3 p1, Vector3 p2, Vector3 p3, float t)
{
    constexpr float kMinTangentLengthSquared = 1.0e-8f;

    const Vector3 firstDerivative = CubicBezierTangent(p0, p1, p2, p3, t);
    const float firstLengthSquared = firstDerivative.LengthSquared();
    if (!std::isfinite(firstLengthSquared))
        return std::nullopt;
    if (firstLengthSquared >= kMinTangentLengthSquared)
        return firstDerivative.Normalize();

    // Shift to p0 so De Casteljau stays well-conditioned at large world offsets.
    const Vector3 a1 = p1 - p0;
    const Vector3 a2 = p2 - p0;
    const Vector3 a3 = p3 - p0;
    const Vector3 q0 = a1 * t;
    const Vector3 q1 = Mathematics::Lerp(a1, a2, t);
    const Vector3 q2 = Mathematics::Lerp(a2, a3, t);
    const Vector3 r0 = Mathematics::Lerp(q0, q1, t);
    const Vector3 r1 = Mathematics::Lerp(q1, q2, t);
    const Vector3 point = Mathematics::Lerp(r0, r1, t);

    const Vector3 secondLeg = (t <= 0.5f) ? (q2 - point) : (point - q0);
    const float secondLengthSquared = secondLeg.LengthSquared();
    if (!std::isfinite(secondLengthSquared))
        return std::nullopt;
    if (secondLengthSquared >= kMinTangentLengthSquared)
        return secondLeg.Normalize();

    const Vector3 thirdLeg = (t <= 0.5f) ? (a3 - point) : point;
    const float thirdLengthSquared = thirdLeg.LengthSquared();
    if (!std::isfinite(thirdLengthSquared) || thirdLengthSquared < kMinTangentLengthSquared)
        return std::nullopt;
    return thirdLeg.Normalize();
}

// Catmull-Rom spline evaluation between p1 and p2, using p0 and p3 as context points.
// Parameter t in [0,1] interpolates from p1 (t=0) to p2 (t=1).
inline Vector3 CatmullRom(Vector3 p0, Vector3 p1, Vector3 p2, Vector3 p3, float t)
{
    float t2 = t * t;
    float t3 = t2 * t;
    return p0 * MulAdd(-0.5f, t, MulAdd(-0.5f, t3, t2)) +
           p1 * (MulAdd(1.5f, t3, -(2.5f * t2)) + 1.0f) +
           p2 * MulAdd(0.5f, t, MulAdd(-1.5f, t3, 2.0f * t2)) +
           p3 * MulAdd(0.5f, t3, -(0.5f * t2));
}

// Tangent of a Catmull-Rom spline at parameter t.
inline Vector3 CatmullRomTangent(Vector3 p0, Vector3 p1, Vector3 p2, Vector3 p3, float t)
{
    float t2 = t * t;
    return p0 * (MulAdd(-1.5f, t2, 2.0f * t) - 0.5f) +
           p1 * MulAdd(4.5f, t2, -(5.0f * t)) +
           p2 * (MulAdd(-4.5f, t2, 4.0f * t) + 0.5f) +
           p3 * MulAdd(1.5f, t2, -t);
}

} // namespace GameEngine::Math
