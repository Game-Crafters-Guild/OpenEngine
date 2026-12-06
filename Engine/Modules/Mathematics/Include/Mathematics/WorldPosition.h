#pragma once

#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/Vector3Int.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <type_traits>

namespace GameEngine {
namespace Mathematics {

/// Meters along each axis of one world sector, the cell of the split to a 32-bit position.
inline constexpr double kWorldSectorSize = 1024.0;

/// Meters from the origin on one axis within which a build frame's anchor is 0, the bound included.
inline constexpr double kNearOriginFrameMeters = 16384.0;

namespace WorldPositionDetail {

// The split of one axis: sector = floor(meters / kWorldSectorSize + 0.5), local in [-512, 512).
// A local that rounds up to +512 in 32 bits moves to the next sector as -512. The sector is a double.
inline double SplitAxisSector(double meters, float& outLocal)
{
    constexpr float kSectorSize = static_cast<float>(kWorldSectorSize);
    constexpr float kHalfSector = 0.5f * kSectorSize;
    double sector = std::floor(meters / kWorldSectorSize + 0.5);
    float local = static_cast<float>(meters - sector * kWorldSectorSize);
    if (local >= kHalfSector)
    {
        sector += 1.0;
        local -= kSectorSize;
    }
    outLocal = local;
    return sector;
}

// The anchor of one axis (WorldPosition::FrameAnchor): 0 within kNearOriginFrameMeters, else the sector origin.
inline double FrameAnchorAxis(double meters)
{
    if (std::abs(meters) <= kNearOriginFrameMeters)
        return 0.0;
    float local = 0.0f;
    return SplitAxisSector(meters, local) * kWorldSectorSize;
}

// Whether a sector of SplitAxisSector is inside the int32 range that SplitAxis returns. False for NaN.
inline bool IsInt32Sector(double sector)
{
    return sector > static_cast<double>(INT32_MIN) && sector < static_cast<double>(INT32_MAX);
}

inline int32_t SplitAxis(double meters, float& outLocal)
{
    const double sector = SplitAxisSector(meters, outLocal);
    assert(IsInt32Sector(sector) && "WorldPosition::ToSector: the position is outside the int32 sector range");
    return static_cast<int32_t>(sector);
}

// The sector of SplitAxis, clamped to [minAxis, maxAxis].
inline int32_t SplitAxisClamped(double meters, int32_t minAxis, int32_t maxAxis)
{
    float local = 0.0f;
    const double sector = SplitAxisSector(meters, local);
    return static_cast<int32_t>(std::clamp(sector, static_cast<double>(minAxis), static_cast<double>(maxAxis)));
}

} // namespace WorldPositionDetail

/// An exact world position in meters, three doubles: the spacing is 0.12 mm at 1e12 m.
/// It has no implicit conversion to or from `Vector3`, and two positions do not add.
struct WorldPosition
{
    double X = 0.0;
    double Y = 0.0;
    double Z = 0.0;

    /// The same point as a position. Exact: a float widens to a double.
    static WorldPosition FromVector3(const Vector3& meters)
    {
        return WorldPosition{meters.x, meters.y, meters.z};
    }

    /// The point `sector * kWorldSectorSize + local`. Exact for a local in [-512, 512) whose
    /// smallest bit is not below the spacing of a double at the position.
    static WorldPosition FromSector(const Vector3Int& sector, const Vector3& local)
    {
        return WorldPosition{static_cast<double>(sector.x) * kWorldSectorSize + local.x,
                             static_cast<double>(sector.y) * kWorldSectorSize + local.y,
                             static_cast<double>(sector.z) * kWorldSectorSize + local.z};
    }

    /// The smallest value of each axis of `a` and `b`. Exact: it compares and copies doubles.
    static WorldPosition Min(const WorldPosition& a, const WorldPosition& b)
    {
        return WorldPosition{std::min(a.X, b.X), std::min(a.Y, b.Y), std::min(a.Z, b.Z)};
    }

    /// The largest value of each axis of `a` and `b`. Exact: it compares and copies doubles.
    static WorldPosition Max(const WorldPosition& a, const WorldPosition& b)
    {
        return WorldPosition{std::max(a.X, b.X), std::max(a.Y, b.Y), std::max(a.Z, b.Z)};
    }

    /// The one split: the sector is floor(x / kWorldSectorSize + 0.5) and the local is in [-512, 512),
    /// within 2^-16 m of the position. Compare composed positions, never the sectors of two splits.
    /// Each axis must be inside the int32 sector range (2.2e12 m); an assert stops a position outside it.
    void ToSector(Vector3Int& outSector, Vector3& outLocal) const
    {
        outSector = Vector3Int(WorldPositionDetail::SplitAxis(X, outLocal.x), WorldPositionDetail::SplitAxis(Y, outLocal.y),
                               WorldPositionDetail::SplitAxis(Z, outLocal.z));
    }

    /// Whether ToSector can split this position: each axis inside the int32 sector range, about 2.2e12 m
    /// from the origin. False for a NaN or infinite axis.
    bool IsInSectorRange() const
    {
        float local = 0.0f;
        return WorldPositionDetail::IsInt32Sector(WorldPositionDetail::SplitAxisSector(X, local)) &&
               WorldPositionDetail::IsInt32Sector(WorldPositionDetail::SplitAxisSector(Y, local)) &&
               WorldPositionDetail::IsInt32Sector(WorldPositionDetail::SplitAxisSector(Z, local));
    }

    /// The sector of ToSector with each axis clamped to [minAxis, maxAxis], for a packed sector range.
    Vector3Int ToSectorClamped(int32_t minAxis, int32_t maxAxis) const
    {
        return Vector3Int(WorldPositionDetail::SplitAxisClamped(X, minAxis, maxAxis),
                          WorldPositionDetail::SplitAxisClamped(Y, minAxis, maxAxis),
                          WorldPositionDetail::SplitAxisClamped(Z, minAxis, maxAxis));
    }

    /// The anchor of a build frame at this position: on each axis 0 within kNearOriginFrameMeters
    /// of the origin, else the origin of the sector that ToSector gives on that axis.
    /// A build in the frame subtracts the anchor in double and rounds once: 0 keeps `p - WorldPosition{}`.
    WorldPosition FrameAnchor() const
    {
        return WorldPosition{WorldPositionDetail::FrameAnchorAxis(X), WorldPositionDetail::FrameAnchorAxis(Y),
                             WorldPositionDetail::FrameAnchorAxis(Z)};
    }

    /// The offset from `b` to `a`: subtracts in double and rounds once, within 1 cm while |a - b| < 131 km.
    /// `p - WorldPosition{}` is the marked narrowing to the origin: past 131 km it is outside this bound.
    friend Vector3 operator-(const WorldPosition& a, const WorldPosition& b)
    {
        return Vector3(static_cast<float>(a.X - b.X), static_cast<float>(a.Y - b.Y), static_cast<float>(a.Z - b.Z));
    }

    /// The offset in meters from `origin` to this position, in double: one double subtraction per axis and
    /// no rounding to float. Use it where `operator-` is too coarse, such as a planet's center to a point.
    Vector3F64 ExactOffsetFrom(const WorldPosition& origin) const
    {
        return Vector3F64(X - origin.X, Y - origin.Y, Z - origin.Z);
    }

    /// The position moved by `offset`, added in double.
    friend WorldPosition operator+(const WorldPosition& p, const Vector3& offset)
    {
        return WorldPosition{p.X + offset.x, p.Y + offset.y, p.Z + offset.z};
    }

    /// The position moved by an offset in double, added in double: nothing rounds to float.
    friend WorldPosition operator+(const WorldPosition& p, const Vector3F64& offset)
    {
        return WorldPosition{p.X + offset.X, p.Y + offset.Y, p.Z + offset.Z};
    }

    /// The point a fraction `t` of the way from `a` to `b`: `a` at 0, `b` at 1. The offset is rounded
    /// once to float, as in `operator-`, so the point is within 1 cm while |b - a| < 131 km. A pose
    /// between two simulation steps is this blend by the clock's alpha.
    static WorldPosition Lerp(const WorldPosition& a, const WorldPosition& b, float t)
    {
        return a + (b - a) * t;
    }

    friend bool operator==(const WorldPosition&, const WorldPosition&) = default;
};
static_assert(std::is_standard_layout_v<WorldPosition>);
static_assert(std::is_trivially_copyable_v<WorldPosition>);
static_assert(sizeof(WorldPosition) == 3 * sizeof(double));

/// The coordinate of a sector's origin on one axis in a pattern of `tilesPerMeter` tiles per meter, within one
/// tile: Fract(sector * kWorldSectorSize * tilesPerMeter) in double, rounded once; zero at sector 0. A shader adds
/// it last to `relative * tilesPerMeter`, so a world point keeps its pattern coordinate in every sector.
inline float SectorOriginPatternCoordinate(int32_t sector, double tilesPerMeter)
{
    return static_cast<float>(Math::Fract(static_cast<double>(sector) * kWorldSectorSize * tilesPerMeter));
}

} // namespace Mathematics
} // namespace GameEngine
