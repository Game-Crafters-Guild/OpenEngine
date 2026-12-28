#pragma once

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <array>
#include <type_traits>

namespace GameEngine::Wind
{

/// Air speed that produces a full grass response and the default tree sway.
inline constexpr float32 kVegetationReferenceSpeed = 8.0f;

// The gust strength is centered on the sampled mean. The outer one percent at each end clamps.
inline constexpr float32 kMeanStrength = 0.590f;
inline constexpr float32 kStrengthHalfRange = 0.212f;

/// The most layers of wind by height one scene holds.
inline constexpr uint32 kMaxWindLayers = 4;

/// The wind at one height: world Y on a flat world, meters above the radius on a planet.
struct WindLayer
{
    float32 HeightMeters = 0.0f;
    /// Degrees in the local frame: 0 is east (+X on a flat world), 90 is north (+Z).
    float32 BlowsTowardDegrees = 0.0f;
    float32 SpeedMetersPerSecond = 0.0f;
    float32 VerticalSpeed = 0.0f;

    /// Horizontal meters per second in the local frame, east and north.
    Mathematics::Vector2 Velocity() const;
};

/// The scene's wind: the direction the air moves to, its speed, its gusts and its layers by height.
/// An empty profile is calm. A Wind Volume supplies the air velocity and gusts.
struct WindSettings
{
    /// Degrees in the local frame: 0 is east (+X on a flat world), 90 is north (+Z).
    float32 BlowsTowardDegrees = 0.0f;
    float32 SpeedMetersPerSecond = 0.0f;
    float32 VerticalSpeed = 0.0f;
    /// 0 to 1: the share of the speed that rises and falls. At 0.35 the wind moves between 65% and
    /// 135% of its speed and averages its speed.
    float32 Gustiness = 0.0f;
    /// Meters: the length of the largest gust. Above 0.
    float32 GustSizeMeters = 70.0f;
    /// Picks the gust pattern.
    float32 GustSeed = 3.0f;
    /// The fields above are the wind at height 0. Between two heights the wind is the blend of the
    /// two; above the highest layer it is that layer's wind.
    std::array<WindLayer, kMaxWindLayers> Layers{};
    uint32 LayerCount = 0;

    /// Meters per second in world axes: the wind at height 0 on a flat world. It moves the gust pattern on
    /// every world.
    Mathematics::Vector3 GroundVelocity() const;
};

static_assert(std::is_trivially_copyable_v<WindSettings>);

} // namespace GameEngine::Wind
