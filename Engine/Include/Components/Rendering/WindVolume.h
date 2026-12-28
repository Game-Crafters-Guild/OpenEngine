#pragma once

#include "Types/Types.h"

namespace GameEngine::Components
{

enum class WindVolumeShape : int32
{
    Box = 0,
    Sphere = 1,
    Capsule = 2,
    Cylinder = 3,
};

enum class WindVolumeBlendMode : int32
{
    Additive = 0,
    Override = 1,
};

// The most layers of wind by height a WindVolume holds.
inline constexpr uint32 kMaxWindVolumeLayers = 4;
inline constexpr float32 kWindVolumeMaxSpeed = 200.0f;
inline constexpr float32 kWindVolumeMinGustSize = 1.0f;
inline constexpr float32 kWindVolumeMaxGustSize = 10000.0f;

// The wind at one height: world Y on a flat world, meters above the radius on a planet.
struct WindVolumeLayer
{
    // @ge-tooltip Height in meters: world Y on a flat world, meters above the radius on a planet.
    float32 Height = 500.0f;
    // @ge-tooltip The direction the air moves to, in degrees. 0 is +X (east), 90 is +Z (north).
    float32 BlowsToward = 30.0f;
    // @ge-tooltip Meters per second.
    // @ge-range 0 200
    float32 Speed = 8.0f;
};

struct WindVolume
{
    bool IsGlobal = false;
    WindVolumeShape Shape = WindVolumeShape::Box;
    WindVolumeBlendMode BlendMode = WindVolumeBlendMode::Override;
    float32 BlendDistance = 2.0f;
    float32 Weight = 1.0f;
    int32 Priority = 0;

    float32 DirectionX = 0.5f;
    float32 DirectionY = 0.0f;
    float32 DirectionZ = 0.5f;
    // @ge-tooltip Wind speed in meters per second.
    // @ge-range 0 200
    float32 Speed = 1.0f;
    // @ge-tooltip The fraction of the speed that rises and falls with gusts.
    // @ge-range 0 1
    float32 Turbulence = 0.35f;
    float32 GustFrequency = 0.5f;
    // @ge-tooltip Width of a gust in meters.
    // @ge-range 1 10000
    float32 GustScale = 70.0f;
    float32 GustSeed = 3.0f;
    // @ge-range 0 4
    uint32 LayerCount = 0;
    WindVolumeLayer Layers[kMaxWindVolumeLayers];
};

} // namespace GameEngine::Components
