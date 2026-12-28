#pragma once
#include <GameSDK/Component.h>

namespace Game
{
struct Marked : ECS::ComponentBase
{
};
struct Counted : ECS::ComponentBase
{
};
struct Health : Marked, Counted
{
    float Current = 100.0f;
};
}
