#pragma once
#include <GameSDK/Component.h>

// Turns around the vertical axis.
struct Spinner : ECS::ComponentBase
{
    float DegreesPerSecond = 90.0f;
};
