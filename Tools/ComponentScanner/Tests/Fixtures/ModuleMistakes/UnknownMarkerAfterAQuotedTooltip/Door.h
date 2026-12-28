#pragma once
#include <GameSDK/GameSDK.h>

struct Door : ECS::ComponentBase
{
    float Angle = 0.0f; // @ge-tooltip "The angle, \"open\" at 90" @ge-rnage 0 90
};
