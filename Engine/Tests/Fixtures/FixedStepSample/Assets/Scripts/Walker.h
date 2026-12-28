#pragma once
#include <GameSDK/Component.h>

// A character that walks around a square, one side after the other.
struct Walker : ECS::ComponentBase
{
    float Speed = 2.0f;       // @ge-tooltip "Meters per second"
    float SideSeconds = 2.0f; // @ge-range 0.1 60 @ge-tooltip "The time on one side of the square"
};
