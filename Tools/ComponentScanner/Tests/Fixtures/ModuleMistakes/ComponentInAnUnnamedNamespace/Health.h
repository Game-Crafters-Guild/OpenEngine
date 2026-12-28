#pragma once
#include <GameSDK/Component.h>

namespace
{
struct Health : ECS::ComponentBase
{
    float Value = 1.0f;
};
}
