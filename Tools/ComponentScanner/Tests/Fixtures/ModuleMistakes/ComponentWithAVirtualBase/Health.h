#pragma once
#include <GameSDK/Component.h>

namespace Game
{
struct Marked : ECS::ComponentBase
{
};
struct Health : virtual Marked
{
    float Current = 100.0f;
};
}
