#pragma once

#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <cmath>

namespace GameEngine {
namespace Mathematics {

/// An axis-aligned box in world meters with exact corners: Min is at or below Max on every axis.
/// It is the world-space form of `AABB`, for a box far from the world origin.
struct WorldBounds
{
    WorldPosition Min;
    WorldPosition Max;

    /// The box that has `a` and `b` as opposite corners, given in any corner order.
    static WorldBounds FromCorners(const WorldPosition& a, const WorldPosition& b)
    {
        return WorldBounds{WorldPosition::Min(a, b), WorldPosition::Max(a, b)};
    }

    /// Grows the box to hold `point`.
    void Expand(const WorldPosition& point)
    {
        Min = WorldPosition::Min(Min, point);
        Max = WorldPosition::Max(Max, point);
    }

    /// The distance in meters from `point` to the nearest point of the box, in double; 0 inside it.
    double DistanceTo(const WorldPosition& point) const
    {
        const double dx = std::max({Min.X - point.X, 0.0, point.X - Max.X});
        const double dy = std::max({Min.Y - point.Y, 0.0, point.Y - Max.Y});
        const double dz = std::max({Min.Z - point.Z, 0.0, point.Z - Max.Z});
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    }
};

} // namespace Mathematics
} // namespace GameEngine
