#pragma once

#include "Types/Types.h"

#include <type_traits>

namespace GameEngine::Components
{

// The most layers of wind by height a SceneWind holds.
inline constexpr uint32 kMaxSceneWindLayers = 4;
// The ranges of a SceneWind's values: SceneWindSystem replaces a value outside its range by the nearest
// bound, and each field's @ge-range states the same numbers. A direction wraps into [0, 360).
inline constexpr float32 kSceneWindMaxSpeed = 200.0f;
inline constexpr float32 kSceneWindMinGustSize = 1.0f;
inline constexpr float32 kSceneWindMaxGustSize = 10000.0f;

// The wind at one height: world Y on a flat world, meters above the radius on a planet.
struct SceneWindLayer
{
    // @ge-tooltip Height in meters: world Y on a flat world, meters above the radius on a planet.
    float32 Height = 500.0f;
    // @ge-tooltip The direction the air moves to, in degrees. 0 is +X (east), 90 is +Z (north).
    float32 BlowsToward = 30.0f;
    // @ge-tooltip Meters per second.
    // @ge-range 0 200
    float32 Speed = 8.0f;
};

// The one wind of a scene. A reader takes it through WindECS::SceneWindQuery, a script through Wind.SampleNow
// and Wind.SampleMean. The first SceneWind of the scene applies; a scene without one has the default wind.
// @ge-no-add        the scene's one wind, set from a scene file or a script
struct SceneWind
{
    // @ge-tooltip The direction the air moves to, in degrees. 0 is +X (east), 90 is +Z (north).
    float32 BlowsToward = 30.0f;
    // @ge-tooltip Meters per second at height 0. 8 is a fresh breeze, 20 a gale.
    // @ge-range 0 200
    float32 Speed = 8.0f;
    // @ge-tooltip The share of the speed that rises and falls. At 0.35 the wind moves between 65% and 135% of its speed and averages its speed.
    // @ge-range 0 1
    float32 Gustiness = 0.35f;
    // @ge-tooltip Meters. The length of the largest gust.
    // @ge-range 1 10000
    float32 GustSize = 70.0f;
    // @ge-tooltip Picks the gust pattern. Two scenes with the same seed have the same gusts.
    float32 GustSeed = 3.0f;
    // @ge-tooltip The layers in use, from the first. Between two heights the wind is the blend of the two; above the highest layer it is that layer's wind.
    // @ge-range 0 4
    uint32 LayerCount = 0;
    SceneWindLayer Layers[kMaxSceneWindLayers];
};

static_assert(std::is_trivially_copyable_v<SceneWind>);
static_assert(std::is_standard_layout_v<SceneWind>);

} // namespace GameEngine::Components
