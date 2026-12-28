#pragma once
#include <GameSDK/Component.h>

namespace Game
{
struct Stat : ECS::ComponentBase
{
    float Value = 1.0f;
};
struct Health : Stat
{
    float Regeneration = 0.5f;
};
}
