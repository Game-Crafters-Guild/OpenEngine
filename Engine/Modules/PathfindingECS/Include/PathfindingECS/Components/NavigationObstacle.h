#pragma once
#include "Types/Types.h"
#include <type_traits>

namespace GameEngine::Components
{

// A vertical cylinder of Radius about the entity's position. A grid surface blocks the cells under it. With Carve,
// a mesh surface cuts the ground within Height above or below out of its tiles and rebakes them when it changes.
// Without Carve, the agents of every mesh surface steer round it as a body at its WorldTransform; nothing bakes.
struct NavigationObstacle
{
    float32 Radius = 0.5f;
    float32 Height = 2.0f;
    bool Carve = false;
};

static_assert(std::is_trivially_copyable_v<NavigationObstacle>);
static_assert(std::is_standard_layout_v<NavigationObstacle>);

} // namespace GameEngine::Components
